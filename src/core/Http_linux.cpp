// core/Http on Linux: the shared transport and getLimited() on libcurl, with the behavior of the WinHTTP ones
// (Http_win.cpp): redirects, gzip / deflate (and whatever else libcurl decodes), no cookies, HTTP/2 when offered, a 20 s
// connect / stall timeout, cancellation, the app-wide proxy (core/Proxy: applyToCurl per request). One libcurl share
// (DNS cache, TLS sessions, connection pool) for every request of the process, as the WinHTTP session was.
#include "core/Http.h"

#include "core/HttpInternal.h"
#include "core/Log.h"
#include "core/Proxy.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <memory>
#include <mutex>
#include <vector>

namespace st::http {

namespace {

using detail::kUserAgent;
using detail::startsWithNoCase;
using Clock = std::chrono::steady_clock;

// SHADETUBE_OFFLINE: a proxy whose name never resolves (".invalid", RFC 6761), so every request fails the way it does
// on a PC without a connection: at the name lookup.
constexpr char kDeadProxy[] = "http://shadetube-offline.invalid:9";

void globalInit() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// The process-wide share (DNS answers and TLS sessions), one per network: networkChanged() retires it (the old
// network's answers only make requests wait for dead addresses) and the next request starts a new one. A retired share
// is freed once no handle is attached to it any more (curl_share_cleanup refuses one that is in use). Handles are
// attached under the same lock, so a share is never freed between being handed out and being used. libcurl calls
// lock / unlock per data kind; one mutex each. The connection cache is not shared: libcurl doesn't support sharing it
// between concurrent threads (CURL_LOCK_DATA_CONNECT; parallel requests crashed in curl_multi_perform). Connections
// are reused per thread instead (Easy below).
class Share {
public:
    static void attach(CURL* h) {
        std::lock_guard lock(registry());
        if (!current()) current() = new Share();
        curl_easy_setopt(h, CURLOPT_SHARE, current()->share_);
    }
    static void renew() {
        std::lock_guard lock(registry());
        if (current()) retired().push_back(current());
        current() = nullptr;
        std::erase_if(retired(), [](Share* s) {
            if (curl_share_cleanup(s->share_) != CURLSHE_OK) return false;   // CURLSHE_IN_USE: a later call
            delete s;
            return true;
        });
    }

private:
    static std::mutex& registry() {
        static std::mutex m;
        return m;
    }
    static Share*& current() {
        static Share* s = nullptr;
        return s;
    }
    static std::vector<Share*>& retired() {
        static std::vector<Share*> v;
        return v;
    }
    Share() {
        globalInit();
        share_ = curl_share_init();
        curl_share_setopt(share_, CURLSHOPT_LOCKFUNC, &Share::lock);
        curl_share_setopt(share_, CURLSHOPT_UNLOCKFUNC, &Share::unlock);
        curl_share_setopt(share_, CURLSHOPT_USERDATA, this);
        curl_share_setopt(share_, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(share_, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    }
    static void lock(CURL*, curl_lock_data data, curl_lock_access, void* self) {
        static_cast<Share*>(self)->mutex_[static_cast<size_t>(data) % kLocks].lock();
    }
    static void unlock(CURL*, curl_lock_data data, void* self) {
        static_cast<Share*>(self)->mutex_[static_cast<size_t>(data) % kLocks].unlock();
    }
    static constexpr size_t kLocks = 8;
    CURLSH* share_ = nullptr;
    std::mutex mutex_[kLocks];
};

// Bumped by networkChanged(): a thread's kept handle from an older network is dropped with its connections.
std::atomic<uint64_t> g_network{0};

// The handle a thread keeps between its requests: curl_easy_reset clears the options but keeps the live connections,
// so the thread's next request to the same host reuses one (WinHTTP pools them per session).
struct ThreadHandle {
    CURL* h = nullptr;
    uint64_t network = 0;
    bool busy = false;
    ~ThreadHandle() {
        if (h) curl_easy_cleanup(h);
    }
};

ThreadHandle& threadHandle() {
    thread_local ThreadHandle t;
    return t;
}

// One request's handle: the thread's kept one, or its own while that one is busy (a request made from a callback).
struct Easy {
    CURL* h = nullptr;
    curl_slist* headers = nullptr;
    bool kept = false;
    Easy() {
        globalInit();
        ThreadHandle& t = threadHandle();
        if (!t.busy) {
            const uint64_t network = g_network.load();
            if (t.h && t.network != network) {
                curl_easy_cleanup(t.h);
                t.h = nullptr;
            }
            if (t.h) {
                curl_easy_reset(t.h);
            } else {
                t.h = curl_easy_init();
                t.network = network;
            }
            if (t.h) {
                t.busy = true;
                h = t.h;
                kept = true;
                return;
            }
        }
        h = curl_easy_init();
    }
    ~Easy() {
        if (kept) {
            curl_easy_setopt(h, CURLOPT_SHARE, nullptr);   // a retired share can be freed while the handle waits
            curl_easy_setopt(h, CURLOPT_HTTPHEADER, nullptr);   // freed below
            threadHandle().busy = false;
        } else if (h) {
            curl_easy_cleanup(h);
        }
        if (headers) curl_slist_free_all(headers);
    }
    Easy(const Easy&) = delete;
    Easy& operator=(const Easy&) = delete;
};

// Dev: SHADETUBE_YOUTUBE_FAMILY=v4|v6 starts YouTube requests on that family (to try the bot-check switch on a
// network that flags one of them).
IpFamily initialYoutubeFamily() {
    const char* v = std::getenv("SHADETUBE_YOUTUBE_FAMILY");
    const std::string_view s = v ? v : "";
    return s == "v4" ? IpFamily::V4 : s == "v6" ? IpFamily::V6 : IpFamily::Any;
}

std::atomic<IpFamily> gYoutubeFamily{initialYoutubeFamily()};

// youtube.com, its subdomains, youtu.be, googlevideo.com (Innertube, watch pages, manifests, streams).
bool youtubeHost(std::string_view url) {
    size_t start = url.find("://");
    start = start == std::string_view::npos ? 0 : start + 3;
    std::string_view host = url.substr(start, url.find_first_of("/:?#", start) - start);
    auto endsWith = [&](std::string_view d) {
        return host == d || (host.size() > d.size() && host.ends_with(d) && host[host.size() - d.size() - 1] == '.');
    };
    return endsWith("youtube.com") || endsWith("youtu.be") || endsWith("googlevideo.com");
}

long curlResolve(IpFamily f) {
    return f == IpFamily::V4 ? CURL_IPRESOLVE_V4 : f == IpFamily::V6 ? CURL_IPRESOLVE_V6 : CURL_IPRESOLVE_WHATEVER;
}

// The address family for a transfer of `url` (see Http.h): a stream URL's own, else YouTube's, else any.
long resolveFor(const std::string& url) {
    if (!youtubeHost(url)) return CURL_IPRESOLVE_WHATEVER;
    if (const IpFamily bound = familyOfUrl(url); bound != IpFamily::Any) return curlResolve(bound);
    return curlResolve(gYoutubeFamily.load(std::memory_order_relaxed));
}

void prepare(CURL* h, const std::string& url) {
    Share::attach(h);
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
#ifdef __ANDROID__
    // OpenSSL ignores SSL_CERT_FILE in an app (it runs with AT_SECURE): the bundle main_android.cpp writes, by name.
    if (const char* ca = std::getenv("SSL_CERT_FILE")) curl_easy_setopt(h, CURLOPT_CAINFO, ca);
#endif
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#endif
    curl_easy_setopt(h, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    // The address family (set every time: handles are reused) only for a direct transfer: through a proxy it would be
    // the family of the connection to the proxy, and the proxy decides the route to YouTube (an IPv4-only proxy with
    // an IPv6 exit hands out ip=<IPv6> stream URLs).
    const bool proxied = proxy::applyToCurl(h, url);
    curl_easy_setopt(h, CURLOPT_IPRESOLVE, proxied ? CURL_IPRESOLVE_WHATEVER : resolveFor(url));
}

using detail::quitting;
using YoutubeExplode::Exceptions::OperationCanceledException;

// The shared transport's requests: decoding on, the dead proxy for SHADETUBE_OFFLINE.
void common(CURL* h, const std::string& url) {
    prepare(h, url);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");   // decode whatever comes; our Accept-Encoding header says what
    if (simulatedOffline()) curl_easy_setopt(h, CURLOPT_PROXY, kDeadProxy);
#if LIBCURL_VERSION_NUM >= 0x075700
    // A transfer stopped while its name is still being looked up (cancelled, cancelAll) does not wait for the lookup:
    // libcurl leaves its resolver thread to end by itself.
    curl_easy_setopt(h, CURLOPT_QUICK_EXIT, 1L);
#endif
}

// ---- the shared transport ---------------------------------------------------------------------------------------

struct Transfer {
    HttpResponse* response;
    const CancellationToken* ct;
    bool readOnly;   // cancelAll() stops it

    bool stopped() const { return ct->isCancellationRequested() || (readOnly && quitting()); }
};

size_t onHeader(char* data, size_t size, size_t count, void* user) {
    auto* t = static_cast<Transfer*>(user);
    std::string_view line(data, size * count);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    if (line.starts_with("HTTP/")) {   // a new response (a redirect's, 100 Continue): start over
        t->response->headers.clear();
        return size * count;
    }
    const size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
        auto trim = [](std::string_view s) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
            return std::string(s);
        };
        t->response->headers.emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
    }
    return size * count;
}

size_t onBody(char* data, size_t size, size_t count, void* user) {
    auto* t = static_cast<Transfer*>(user);
    if (t->stopped()) return 0;
    t->response->body.append(data, size * count);
    return size * count;
}

int onProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return static_cast<Transfer*>(user)->stopped() ? 1 : 0;
}

class CurlClient final : public YoutubeExplode::Http::IHttpClient {
public:
    HttpResponse send(const HttpRequest& request, const CancellationToken& ct) override {
        ct.throwIfCancellationRequested();
        HttpResponse response;
        Transfer t{&response, &ct, detail::readOnly(request.method)};
        if (t.stopped()) throw OperationCanceledException();
        Easy e;
        if (!e.h) throw YoutubeExplode::Exceptions::HttpRequestException("libcurl unavailable");
        for (const auto& [name, value] : request.headers) e.headers = curl_slist_append(e.headers, (name + ": " + value).c_str());
        e.headers = curl_slist_append(e.headers, "Expect:");   // no "100-continue" round trip for POST bodies
        CURL* h = e.h;
        common(h, request.url);
        curl_easy_setopt(h, CURLOPT_HTTPHEADER, e.headers);
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(h, CURLOPT_MAXREDIRS, static_cast<long>(kMaxRedirects));
        curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &onHeader);
        curl_easy_setopt(h, CURLOPT_HEADERDATA, &t);
        curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &onBody);
        curl_easy_setopt(h, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, &onProgress);
        curl_easy_setopt(h, CURLOPT_XFERINFODATA, &t);
        // WinHTTP's 20 s per step: the connection, then a transfer that stalls (no byte for 20 s) fails.
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 20000L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 20L);

        std::string method = request.method;
        for (char& c : method) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (method == "POST") {
            curl_easy_setopt(h, CURLOPT_POST, 1L);
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, request.body.data());
        } else if (method == "HEAD") {
            curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
        } else if (method != "GET") {
            curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method.c_str());
            if (!request.body.empty()) {
                curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
                curl_easy_setopt(h, CURLOPT_POSTFIELDS, request.body.data());
            }
        }

        const CURLcode code = curl_easy_perform(h);
        proxy::reportCurl(h, code);
        long status = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        response.statusCode = static_cast<int>(status);
        if (ct.isCancellationRequested() || (code != CURLE_OK && t.stopped())) throw OperationCanceledException();
        if (code != CURLE_OK)
            throw YoutubeExplode::Exceptions::HttpRequestException(
                std::format("HTTP request to '{}' failed: {}", request.url, curl_easy_strerror(code)), response.statusCode);
        return response;
    }
};

// ---- getLimited -------------------------------------------------------------------------------------------------

struct Limited {
    const Limits* limits;
    const CancellationToken* ct;
    HttpResponse response;
    std::string location, contentType;
    long long contentLength = -1;
    bool headDone = false;
    enum class Stop { None, Redirect, Status, Type, TooLarge } stop = Stop::None;
};

bool redirectStatus(int s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

size_t limitedHeader(char* data, size_t size, size_t count, void* user) {
    auto* l = static_cast<Limited*>(user);
    const size_t n = size * count;
    std::string_view line(data, n);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    if (line.starts_with("HTTP/")) {
        // "HTTP/1.1 200 OK", "HTTP/2 200"
        const size_t sp = line.find(' ');
        l->response.statusCode = sp == std::string_view::npos ? 0 : std::atoi(std::string(line.substr(sp + 1, 3)).c_str());
        l->location.clear();
        l->contentType.clear();
        l->contentLength = -1;
        return n;
    }
    if (line.empty()) {   // the end of the head: decide before any body byte comes
        if (l->response.statusCode == 100) return n;   // "100 Continue": the real answer follows
        l->headDone = true;
        const int s = l->response.statusCode;
        if (redirectStatus(s)) l->stop = Limited::Stop::Redirect;
        else if (s < 200 || s >= 300) l->stop = Limited::Stop::Status;
        else if (l->limits->accept && !l->limits->accept(l->contentType)) l->stop = Limited::Stop::Type;
        else if (l->contentLength > static_cast<long long>(l->limits->maxBytes)) l->stop = Limited::Stop::TooLarge;
        return l->stop == Limited::Stop::None ? n : 0;   // 0 = abort (CURLE_WRITE_ERROR): nothing more is read
    }
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) return n;
    std::string name(line.substr(0, colon));
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string_view value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    if (name == "location") l->location = value;
    else if (name == "content-type") l->contentType = value;
    else if (name == "content-length") l->contentLength = std::atoll(std::string(value).c_str());
    return n;
}

size_t limitedBody(char* data, size_t size, size_t count, void* user) {
    auto* l = static_cast<Limited*>(user);
    const size_t n = size * count;
    if (l->ct->isCancellationRequested() || quitting()) return 0;
    if (l->response.body.size() + n > l->limits->maxBytes) {
        l->stop = Limited::Stop::TooLarge;
        return 0;
    }
    l->response.body.append(data, n);
    return n;
}

int limitedProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return static_cast<Limited*>(user)->ct->isCancellationRequested() || quitting() ? 1 : 0;
}

// The scheme and host of an http(s) URL as libcurl's URL parser reads them; false for anything else.
bool crack(const std::string& url, std::string& host, bool& secure) {
    CURLU* u = curl_url();
    if (!u) return false;
    bool ok = curl_url_set(u, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK;
    char* scheme = nullptr;
    char* h = nullptr;
    if (ok) ok = curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK && curl_url_get(u, CURLUPART_HOST, &h, 0) == CURLUE_OK;
    if (ok) {
        const std::string_view s(scheme);
        ok = (s == "http" || s == "https") && h && *h;
        secure = s == "https";
        if (ok) host = h;
    }
    curl_free(scheme);
    curl_free(h);
    curl_url_cleanup(u);
    return ok;
}

} // namespace

bool simulatedOffline() {
    static const bool offline = [] {
        const char* v = std::getenv("SHADETUBE_OFFLINE");
        const bool on = v && v[0] == '1';
        if (on) ST_LOG_WARN("http", "SHADETUBE_OFFLINE: every request of the shared transport fails as if offline");
        return on;
    }();
    return offline;
}

std::shared_ptr<YoutubeExplode::Http::IHttpClient> client() {
    static const auto instance = std::make_shared<CurlClient>();
    return instance;
}

IpFamily youtubeFamily() { return gYoutubeFamily.load(std::memory_order_relaxed); }

void setYoutubeFamily(IpFamily family) { gYoutubeFamily.store(family, std::memory_order_relaxed); }

const char* familyName(IpFamily family) {
    return family == IpFamily::V4 ? "IPv4" : family == IpFamily::V6 ? "IPv6" : "any";
}

IpFamily familyOfUrl(std::string_view url) {
    std::string_view ip;
    for (std::string_view key : {"?ip=", "&ip="}) {
        if (const size_t at = url.find(key); at != std::string_view::npos) {
            ip = url.substr(at + key.size());
            break;
        }
    }
    if (ip.empty()) {
        if (const size_t at = url.find("/ip/"); at != std::string_view::npos) ip = url.substr(at + 4);
    }
    ip = ip.substr(0, ip.find_first_of("/&?#"));
    if (ip.empty()) return IpFamily::Any;
    if (ip.find(':') != std::string_view::npos || ip.find("%3A") != std::string_view::npos ||
        ip.find("%3a") != std::string_view::npos)
        return IpFamily::V6;
    return std::all_of(ip.begin(), ip.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; }) ? IpFamily::V4
                                                                                                         : IpFamily::Any;
}

void prepareCurl(void* curl, const std::string& url) {
    globalInit();
    prepare(static_cast<CURL*>(curl), url);
}

void networkChanged() {
    globalInit();
    g_network.fetch_add(1);
    Share::renew();
    ST_LOG_INFO("http", "network changed: pooled connections and cached names dropped");
}

bool isLocalUrl(std::string_view url, bool resolve) {
    std::string host;
    bool secure = false;
    if (!crack(std::string(url), host, secure)) return false;
    return isLocalHost(host, resolve);
}

HttpResponse getLimited(const std::string& firstUrl, const Limits& limits, const CancellationToken& ct) {
    ct.throwIfCancellationRequested();
    const auto deadline = Clock::now() + limits.timeout;
    auto left = [&](const char* stage) -> long {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (ms <= 0) throw std::runtime_error(std::format("{} timed out", stage));
        return static_cast<long>(std::min<long long>(ms, 60000));
    };

    // Redirects are followed by this loop (libcurl's own following is off): each target is checked before a request
    // goes to it (a public favicon or feed answering 302 to http://192.168.1.1/... must not reach the user's network).
    std::string url = firstUrl;
    for (int hop = 0;; ++hop) {
        if (quitting()) throw OperationCanceledException();
        std::string host;
        bool secure = false;
        if (!crack(url, host, secure)) throw std::runtime_error(hop == 0 ? "invalid URL" : "invalid redirect");
        if (limits.allowUrl && !limits.allowUrl(url)) {
            if (quitting()) throw OperationCanceledException();   // the check gave up on the name's lookup
            throw RefusedUrl(std::format("{}{} refused", hop == 0 ? "" : "redirect to ", host));
        }

        Easy e;
        if (!e.h) throw std::runtime_error("libcurl unavailable");
        CURL* h = e.h;
        Limited l{&limits, &ct, {}, {}, {}, -1, false, Limited::Stop::None};
        common(h, url);
        const long t = left("connect");
        curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, t);
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, t);
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
        // Wikimedia wants the client named (its User-Agent policy; a browser-like agent from a non-browser gets 429),
        // as MusicBrainz does: every hop on its hosts gets that agent (the redirect to upload.wikimedia.org too).
        auto endsWith = [&host](std::string_view s) {
            if (host.size() < s.size()) return false;
            return startsWithNoCase(std::string_view(host).substr(host.size() - s.size()), s);
        };
        const bool wiki = endsWith("wikimedia.org") || endsWith("wikipedia.org") || endsWith("wikidata.org");
        curl_easy_setopt(h, CURLOPT_USERAGENT, wiki ? "ShadeTube/0.11 ( https://github.com/shadesofdeath/ShadeTube )" : kUserAgent);
        e.headers = curl_slist_append(e.headers, "Accept-Encoding: gzip, deflate");   // the cap counts decoded bytes
        curl_easy_setopt(h, CURLOPT_HTTPHEADER, e.headers);
        curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &limitedHeader);
        curl_easy_setopt(h, CURLOPT_HEADERDATA, &l);
        curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &limitedBody);
        curl_easy_setopt(h, CURLOPT_WRITEDATA, &l);
        curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, &limitedProgress);
        curl_easy_setopt(h, CURLOPT_XFERINFODATA, &l);

        const CURLcode code = curl_easy_perform(h);
        proxy::reportCurl(h, code);
        ct.throwIfCancellationRequested();
        if (code != CURLE_OK && l.stop == Limited::Stop::None && quitting()) throw OperationCanceledException();
        HttpResponse& response = l.response;
        switch (l.stop) {
        case Limited::Stop::Redirect: {
            // As WinHTTP's default policy did: never from https down to plain http (that answer comes back as it is).
            std::string next = resolveUrl(url, l.location);
            if (!next.empty() && !(secure && startsWithNoCase(next, "http://"))) {
                if (hop >= kMaxRedirects) throw std::runtime_error("too many redirects");
                url = std::move(next);
                continue;
            }
            response.body.clear();
            response.headers = {{"Content-Type", l.contentType}};
            return response;
        }
        case Limited::Stop::Status:
            response.body.clear();
            response.headers = {{"Content-Type", l.contentType}};
            return response;
        case Limited::Stop::Type: throw std::runtime_error(std::format("unexpected content type \"{}\"", l.contentType));
        case Limited::Stop::TooLarge: throw std::runtime_error("response too large");
        case Limited::Stop::None: break;
        }
        if (code != CURLE_OK) {
            const char* stage = l.headDone ? "read" : "connect";
            if (code == CURLE_OPERATION_TIMEDOUT) throw std::runtime_error(std::format("{} timed out", stage));
            throw std::runtime_error(std::format("{} failed ({})", stage, curl_easy_strerror(code)));
        }
        response.headers = {{"Content-Type", l.contentType}};
        return response;
    }
}

} // namespace st::http
