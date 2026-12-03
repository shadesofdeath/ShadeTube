// HttpStream on Linux: libcurl's multi interface driven by the owner thread (see HttpStream.h). The body is pulled:
// the write callback queues what arrives and pauses the transfer when enough waits, read() hands it out and resumes
// it. Every wait polls the sockets together with the cancel event. Shoutcast v1's "ICY 200 OK" status line is taken
// as HTTP 200 by curl itself (CURLOPT_HTTP200ALIASES), so no raw socket path is needed here; the app-wide proxy
// (core/Proxy) applies to it as to everything else.
#include "audio/HttpStream.h"

#include "audio/CurlCommon.h"
#include "audio/LiveParsers.h"
#include "audio/Platform.h"
#include "core/Http.h"
#include "core/Proxy.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <thread>

#include <curl/curl.h>

namespace st::audio {

namespace {

// Radio servers are picky about user agents in the other direction: Shoutcast serves its HTML status page to
// browsers ("Mozilla"), so live streams identify as a player.
constexpr char kUserAgent[] = "ShadeTube (Linux; internet radio)";
constexpr long kTimeoutSeconds = 12;          // connect / a stalled body
constexpr uint64_t kTimeoutMs = 12000;
constexpr int kMaxRedirects = 5;              // followed here for public-only requests
constexpr uint64_t kHostCheckMs = 60000;      // a host's local-network check is reused for a minute
constexpr size_t kMaxQueued = 256 * 1024;     // body bytes queued before the transfer pauses

std::string hostOf(const std::string& url) {
    size_t a = url.find("://");
    a = a == std::string::npos ? 0 : a + 3;
    const size_t b = url.find_first_of("/?#", a);
    std::string host = url.substr(a, b == std::string::npos ? std::string::npos : b - a);
    if (const auto at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    if (!host.empty() && host.front() == '[') {   // [v6]:port
        const auto close = host.find(']');
        return host.substr(1, close == std::string::npos ? std::string::npos : close - 1);
    }
    if (const auto colon = host.rfind(':'); colon != std::string::npos) host.erase(colon);
    return host;
}

} // namespace

struct HttpStream::Impl {
    explicit Impl(void* c) : cancel(c) { curl::ensureInit(); }
    ~Impl() {
        closeRequest();
        if (easy) curl_easy_cleanup(easy);
        if (multi) curl_multi_cleanup(multi);
    }

    void* cancel;
    CURLM* multi = nullptr;   // kept between requests: its connection cache keeps the last host's connection alive
    CURL* easy = nullptr;
    bool attached = false;    // easy is in multi (a request is open)
    uint64_t proxyGeneration = 0;
    char errorBuffer[CURL_ERROR_SIZE] = {};
    curl_slist* headerList = nullptr;
    curl_slist* aliases = nullptr;

    int status = 0;
    std::string contentType, finalUrl;
    int64_t contentLength = -1;
    std::map<std::string, std::string> headers;   // the final response's, names in lower case
    bool headersDone = false;
    bool following = false;   // curl follows redirects itself (not public-only)

    std::string queued;       // body bytes received, not read yet
    size_t queuedPos = 0;
    bool paused = false;
    bool done = false;        // the transfer ended
    CURLcode result = CURLE_OK;
    int redirects = 0;

    bool publicOnly = false;
    std::string checkedHost;
    uint64_t checkedAt = 0;
    bool checkedLocal = false;

    bool cancelled() const { return cancel && plat::isSet(cancel); }

    // http::isLocalHost resolves names: on a helper thread, so that the cancel event never waits for a slow DNS
    // server. Cancelled: true (nothing is sent; the stream is going away).
    bool localHost(const std::string& host) {
        const uint64_t now = plat::tickMs();
        if (host == checkedHost && now - checkedAt <= kHostCheckMs) return checkedLocal;
        struct Check {
            void* done = plat::createEvent(true);
            std::atomic<bool> local{false};
            Check() = default;
            Check(const Check&) = delete;
            Check& operator=(const Check&) = delete;
            ~Check() { plat::closeEvent(done); }
        };
        auto check = std::make_shared<Check>();
        std::thread([check, name = host] {
            check->local = http::isLocalHost(name);
            plat::setEvent(check->done);
        }).detach();
        void* handles[2] = {check->done, cancel};
        if (plat::waitAny(handles, cancel ? 2 : 1, plat::kInfinite) != 0) return true;
        checkedLocal = check->local;
        checkedHost = host;
        checkedAt = now;
        return checkedLocal;
    }

    void closeRequest() {
        if (attached) {
            curl_multi_remove_handle(multi, easy);
            attached = false;
        }
        if (headerList) curl_slist_free_all(headerList);
        headerList = nullptr;
        queued.clear();
        queuedPos = 0;
        paused = false;
        done = false;
        result = CURLE_OK;
        headersDone = false;
    }

    static size_t onHeader(char* data, size_t size, size_t count, void* user) {
        auto& d = *static_cast<Impl*>(user);
        const size_t n = size * count;
        if ((n >= 5 && std::memcmp(data, "HTTP/", 5) == 0) || (n >= 4 && std::memcmp(data, "ICY ", 4) == 0)) {
            d.headers.clear();   // a new response (after a redirect / 100 Continue): its own headers
            return n;
        }
        if (n <= 2 && (n == 0 || data[0] == '\r' || data[0] == '\n')) {   // the end of one response's headers
            long code = 0;
            curl_easy_getinfo(d.easy, CURLINFO_RESPONSE_CODE, &code);
            const bool redirect = code >= 300 && code < 400 && d.headers.count("location");
            if (code >= 200 && !(redirect && d.following)) d.headersDone = true;
            return n;
        }
        std::string name, value;
        if (curl::parseHeader(data, n, name, value)) d.headers[name] = value;
        return n;
    }

    static size_t onBody(char* data, size_t size, size_t count, void* user) {
        auto& d = *static_cast<Impl*>(user);
        const size_t n = size * count;
        d.headersDone = true;   // a body means the headers are complete
        if (d.queued.size() - d.queuedPos >= kMaxQueued) {
            d.paused = true;
            return CURL_WRITEFUNC_PAUSE;   // delivered again after curl_easy_pause(CONT)
        }
        if (d.queuedPos > 0 && d.queuedPos == d.queued.size()) {
            d.queued.clear();
            d.queuedPos = 0;
        }
        d.queued.append(data, n);
        return n;
    }

    // Drives the transfer until `ready()` or the end / an error / cancel / timeout. 0 = ready (or ended: see done),
    // 1 = cancelled, 2 = timed out.
    template <class Ready>
    int pump(Ready ready) {
        uint64_t lastProgress = plat::tickMs();
        size_t lastQueued = queued.size();
        for (;;) {
            if (ready() || done) return 0;
            int running = 0;
            curl_multi_perform(multi, &running);
            int left = 0;
            while (CURLMsg* m = curl_multi_info_read(multi, &left)) {
                if (m->msg == CURLMSG_DONE) {
                    done = true;
                    result = m->data.result;
                    curl::report(m->easy_handle, result);
                }
            }
            if (ready() || done) return 0;
            curl_waitfd extra{plat::eventFd(cancel), CURL_WAIT_POLLIN, 0};
            curl_multi_poll(multi, cancel ? &extra : nullptr, cancel ? 1 : 0, 500, nullptr);
            if (cancelled()) return 1;
            if (queued.size() != lastQueued || headersDone) {
                lastQueued = queued.size();
                lastProgress = plat::tickMs();
            } else if (plat::tickMs() - lastProgress > kTimeoutMs + 10000) {
                return 2;   // curl's own timeouts normally end it first
            }
        }
    }

    bool follow(const Request& r, std::string location, std::string& error) {
        closeRequest();
        if (redirects >= kMaxRedirects) {
            error = "too many redirects";
            return false;
        }
        Request next = r;
        next.url = live::resolveUrl(r.url, location);
        ++redirects;
        const bool ok = open(next, error);
        --redirects;
        return ok;
    }

    bool open(const Request& r, std::string& error) {
        closeRequest();
        status = 0;
        contentType.clear();
        contentLength = -1;
        headers.clear();
        finalUrl = r.url;
        if (cancelled()) {
            error = "cancelled";
            return false;
        }
        if (!live::isHttpUrl(r.url) || hostOf(r.url).empty()) {
            error = "invalid URL";
            return false;
        }
        if (publicOnly && localHost(hostOf(r.url))) {
            error = std::format("refused: {} is in the local network", hostOf(r.url));
            return false;
        }
        if (!multi) multi = curl_multi_init();
        if (!easy) easy = curl_easy_init();
        if (!multi || !easy) {
            error = "curl unavailable";
            return false;
        }
        curl_easy_reset(easy);
        following = !publicOnly;
        // Radio CDNs redirect https -> http too. Public only: each hop is checked in follow() first.
        proxyGeneration = curl::prepare(easy, r.url);   // the shared pool, the proxy
        curl::setCommon(easy, kUserAgent, kTimeoutSeconds, kTimeoutSeconds, following, false);
        curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errorBuffer);
        errorBuffer[0] = 0;
        if (!aliases) aliases = curl_slist_append(nullptr, "ICY 200 OK");   // Shoutcast v1
        curl_easy_setopt(easy, CURLOPT_HTTP200ALIASES, aliases);
        curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));   // ICY streams, keep-alive
        if (r.icyMetadata) headerList = curl_slist_append(headerList, "Icy-MetaData: 1");
        if (r.rangeLength > 0) {
            const int64_t from = std::max<int64_t>(0, r.rangeOffset);
            headerList = curl_slist_append(headerList, std::format("Range: bytes={}-{}", from, from + r.rangeLength - 1).c_str());
        }
        if (headerList) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headerList);
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &Impl::onHeader);
        curl_easy_setopt(easy, CURLOPT_HEADERDATA, this);
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Impl::onBody);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, this);
        if (curl_multi_add_handle(multi, easy) != CURLM_OK) {
            error = "curl_multi_add_handle failed";
            return false;
        }
        attached = true;
        const int w = pump([&] { return headersDone; });
        if (w != 0 || (done && result != CURLE_OK)) {
            error = w == 1 ? "cancelled" : w == 2 ? "receive timed out" : curl::error("request", result, errorBuffer);
            closeRequest();
            return false;
        }
        long code = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
        status = static_cast<int>(code);
        if (const auto it = headers.find("content-type"); it != headers.end()) contentType = it->second;
        if (const auto it = headers.find("content-length"); it != headers.end()) {
            int64_t v = -1;
            std::from_chars(it->second.data(), it->second.data() + it->second.size(), v);
            contentLength = v;
        }
        if (char* url = nullptr; curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &url) == CURLE_OK && url) finalUrl = url;
        if (publicOnly && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            if (const auto it = headers.find("location"); it != headers.end() && !it->second.empty())
                return follow(r, it->second, error);
        }
        if (status < 200 || status >= 300) {
            error = std::format("HTTP {}", status);
            closeRequest();
            return false;
        }
        return true;
    }
};

HttpStream::HttpStream(void* cancelEvent) : impl_(std::make_unique<Impl>(cancelEvent)) {}
HttpStream::~HttpStream() {
    if (impl_ && impl_->aliases) curl_slist_free_all(impl_->aliases);
}

void HttpStream::setPublicOnly(bool on) { impl_->publicOnly = on; }
bool HttpStream::open(const Request& request, std::string& error) { return impl_->open(request, error); }
int HttpStream::status() const { return impl_->status; }
std::string HttpStream::contentType() const { return impl_->contentType; }
std::string HttpStream::finalUrl() const { return impl_->finalUrl; }
int64_t HttpStream::contentLength() const { return impl_->contentLength; }
void HttpStream::close() { impl_->closeRequest(); }

std::string HttpStream::header(const char* name) const {
    std::string key = name;
    for (auto& c : key)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const auto it = impl_->headers.find(key);
    return it == impl_->headers.end() ? std::string() : it->second;
}

int64_t HttpStream::read(void* dst, size_t size, std::string& error) {
    Impl& d = *impl_;
    if (!d.attached) {
        error = "not open";
        return -1;
    }
    // The proxy setting changed under an open stream: it ends here (the caller reconnects the new way).
    if (d.proxyGeneration != proxy::generation()) {
        error = "the proxy setting changed";
        d.closeRequest();
        return -1;
    }
    auto available = [&] { return d.queued.size() - d.queuedPos; };
    if (available() == 0 && !d.done) {
        if (d.paused) {
            d.paused = false;
            curl_easy_pause(d.easy, CURLPAUSE_CONT);   // may deliver the held data at once
        }
        const int w = d.pump([&] { return available() > 0; });
        if (w != 0) {
            error = w == 1 ? "cancelled" : "read timed out";
            d.closeRequest();
            return -1;
        }
    }
    if (available() == 0) {
        if (d.result != CURLE_OK) {
            error = curl::error("read", d.result, d.errorBuffer);
            d.closeRequest();
            return -1;
        }
        return 0;   // the end of the body
    }
    const size_t n = std::min(size, available());
    std::memcpy(dst, d.queued.data() + d.queuedPos, n);
    d.queuedPos += n;
    if (d.paused && available() < kMaxQueued / 2) {
        d.paused = false;
        curl_easy_pause(d.easy, CURLPAUSE_CONT);
    }
    return static_cast<int64_t>(n);
}

bool HttpStream::readAll(std::string& body, size_t maxBytes, std::string& error) {
    char chunk[16 * 1024];
    for (;;) {
        const int64_t n = read(chunk, sizeof chunk, error);
        if (n < 0) return false;
        if (n == 0) return true;
        if (body.size() + static_cast<size_t>(n) > maxBytes) {
            error = "response too large";
            close();
            return false;
        }
        body.append(chunk, static_cast<size_t>(n));
    }
}

} // namespace st::audio
