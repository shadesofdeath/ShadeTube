// HttpStream on macOS: NSURLSession streaming + raw POSIX socket fallback for Shoutcast v1 ("ICY 200 OK").
#include "audio/HttpStream.h"

#include "audio/LiveParsers.h"
#include "audio/Platform.h"
#include "core/Http.h"
#include "core/Proxy.h"

#import <CFNetwork/CFNetwork.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace st::audio {

namespace {

// Radio servers are picky about user agents in the other direction: Shoutcast serves its HTML status page to
// browsers ("Mozilla"), so live streams identify as a player.
constexpr char kUserAgent[] = "ShadeTube (macOS; internet radio)";
constexpr uint64_t kTimeoutMs = 12000;
constexpr int kMaxRedirects = 5;
constexpr uint64_t kHostCheckMs = 60000;
constexpr size_t kMaxRawHeader = 16 * 1024;
constexpr size_t kMaxQueued = 256 * 1024;

std::string lowerAscii(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string hostOf(const std::string& url) {
    size_t a = url.find("://");
    a = a == std::string::npos ? 0 : a + 3;
    const size_t b = url.find_first_of("/?#", a);
    std::string host = url.substr(a, b == std::string::npos ? std::string::npos : b - a);
    if (const auto at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    if (!host.empty() && host.front() == '[') {
        const auto close = host.find(']');
        return host.substr(1, close == std::string::npos ? std::string::npos : close - 1);
    }
    if (const auto colon = host.rfind(':'); colon != std::string::npos) host.erase(colon);
    return host;
}

struct UrlParts {
    bool secure = false;
    std::string host;
    uint16_t port = 80;
    std::string pathQuery = "/";
};

bool crackUrl(const std::string& url, UrlParts& out) {
    if (!live::isHttpUrl(url)) return false;
    NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
    if (!u || !u.host || u.host.length == 0) return false;
    NSString* scheme = [u.scheme lowercaseString];
    out.secure = [scheme isEqualToString:@"https"];
    out.host = u.host.UTF8String ? u.host.UTF8String : "";
    if (u.port) {
        out.port = static_cast<uint16_t>(u.port.unsignedShortValue);
    } else {
        out.port = out.secure ? 443 : 80;
    }
    std::string pq;
    if (u.path.length > 0 && u.path.UTF8String) pq = u.path.UTF8String;
    if (pq.empty()) pq = "/";
    if (u.query.length > 0 && u.query.UTF8String) {
        pq += "?";
        pq += u.query.UTF8String;
    }
    out.pathQuery = std::move(pq);
    return !out.host.empty();
}

NSURLSessionConfiguration* makeSessionConfig() {
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.timeoutIntervalForRequest = static_cast<NSTimeInterval>(kTimeoutMs) / 1000.0;
    cfg.timeoutIntervalForResource = 0;   // radio streams can run indefinitely

    if (st::http::simulatedOffline()) {
        cfg.connectionProxyDictionary = @{
            (__bridge NSString*)kCFNetworkProxiesHTTPEnable : @YES,
            (__bridge NSString*)kCFNetworkProxiesHTTPProxy : @"shadetube-offline.invalid",
            (__bridge NSString*)kCFNetworkProxiesHTTPPort : @9,
            (__bridge NSString*)kCFNetworkProxiesHTTPSEnable : @YES,
            (__bridge NSString*)kCFNetworkProxiesHTTPSProxy : @"shadetube-offline.invalid",
            (__bridge NSString*)kCFNetworkProxiesHTTPSPort : @9,
        };
        return cfg;
    }

    const auto p = st::proxy::current();
    if (p.mode == st::proxy::Mode::Off) {
        cfg.connectionProxyDictionary = @{};
    } else if (p.named() && p.usable()) {
        NSString* host = [NSString stringWithUTF8String:p.host.c_str()];
        NSNumber* port = @(p.port);
        if (p.mode == st::proxy::Mode::Http) {
            cfg.connectionProxyDictionary = @{
                (__bridge NSString*)kCFNetworkProxiesHTTPEnable : @YES,
                (__bridge NSString*)kCFNetworkProxiesHTTPProxy : host ?: @"",
                (__bridge NSString*)kCFNetworkProxiesHTTPPort : port,
                (__bridge NSString*)kCFNetworkProxiesHTTPSEnable : @YES,
                (__bridge NSString*)kCFNetworkProxiesHTTPSProxy : host ?: @"",
                (__bridge NSString*)kCFNetworkProxiesHTTPSPort : port,
            };
        } else {
            cfg.connectionProxyDictionary = @{
                (__bridge NSString*)kCFNetworkProxiesSOCKSEnable : @YES,
                (__bridge NSString*)kCFNetworkProxiesSOCKSProxy : host ?: @"",
                (__bridge NSString*)kCFNetworkProxiesSOCKSPort : port,
            };
        }
    }
    return cfg;
}

struct StreamCtx {
    std::mutex mu;
    void* event = nullptr;
    NSURLSessionDataTask* __weak task = nil;
    bool allowAutoRedirect = true;
    bool closed = false;

    int status = 0;
    std::string contentType;
    std::string finalUrl;
    int64_t contentLength = -1;
    std::map<std::string, std::string> headers;
    bool headersDone = false;

    std::string queued;
    size_t queuedPos = 0;
    bool paused = false;
    bool done = false;
    bool icyReject = false;
    std::string error;

    StreamCtx() : event(plat::createEvent(false)) {}
    ~StreamCtx() {
        if (event) plat::closeEvent(event);
    }

    void captureResponseLocked(NSHTTPURLResponse* resp) {
        if (!resp) return;
        status = static_cast<int>(resp.statusCode);
        headers.clear();
        for (id k in resp.allHeaderFields) {
            std::string key = lowerAscii([k description].UTF8String ?: "");
            std::string val = [resp.allHeaderFields[k] description].UTF8String ?: "";
            if (!key.empty()) headers[std::move(key)] = std::move(val);
        }
        if (auto it = headers.find("content-type"); it != headers.end()) contentType = it->second;
        if (auto it = headers.find("content-length"); it != headers.end()) {
            int64_t v = -1;
            std::from_chars(it->second.data(), it->second.data() + it->second.size(), v);
            contentLength = v;
        } else if (resp.expectedContentLength >= 0) {
            contentLength = static_cast<int64_t>(resp.expectedContentLength);
        }
        if (resp.URL.absoluteString.UTF8String) {
            finalUrl = resp.URL.absoluteString.UTF8String;
        }
    }
};

}   // namespace
}   // namespace st::audio

@interface STHttpStreamDelegate : NSObject <NSURLSessionDataDelegate> {
@public
    std::shared_ptr<st::audio::StreamCtx> _ctx;
}
@end

@implementation STHttpStreamDelegate

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completionHandler {
    (void)session;
    (void)task;
    auto c = _ctx;
    if (!c) {
        completionHandler(nil);
        return;
    }
    std::lock_guard<std::mutex> lock(c->mu);
    if (c->closed) {
        completionHandler(nil);
        return;
    }
    if (c->allowAutoRedirect) {
        completionHandler(request);
        return;
    }
    c->captureResponseLocked(response);
    c->headersDone = true;
    st::audio::plat::setEvent(c->event);
    completionHandler(nil);
}

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    (void)dataTask;
    auto c = _ctx;
    if (!c) {
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    std::lock_guard<std::mutex> lock(c->mu);
    if (c->closed) {
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    if (!c->headersDone && [response isKindOfClass:[NSHTTPURLResponse class]]) {
        c->captureResponseLocked(static_cast<NSHTTPURLResponse*>(response));
        c->headersDone = true;
    }
    st::audio::plat::setEvent(c->event);
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    auto c = _ctx;
    if (!c || data.length == 0) return;
    std::lock_guard<std::mutex> lock(c->mu);
    if (c->closed) return;
    if (c->queuedPos > 0 && c->queuedPos == c->queued.size()) {
        c->queued.clear();
        c->queuedPos = 0;
    } else if (c->queuedPos > st::audio::kMaxQueued) {
        c->queued.erase(0, c->queuedPos);
        c->queuedPos = 0;
    }
    c->queued.append(static_cast<const char*>(data.bytes), data.length);
    if (!c->paused && (c->queued.size() - c->queuedPos) >= st::audio::kMaxQueued) {
        c->paused = true;
        [dataTask suspend];
    }
    st::audio::plat::setEvent(c->event);
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    (void)session;
    (void)task;
    auto c = _ctx;
    if (!c) return;
    {
        std::lock_guard<std::mutex> lock(c->mu);
        c->done = true;
        if (error) {
            if ([error.domain isEqualToString:NSURLErrorDomain] &&
                (error.code == NSURLErrorCannotParseResponse || error.code == NSURLErrorBadServerResponse)) {
                c->icyReject = true;
            }
            if (c->error.empty()) {
                if (error.code == NSURLErrorCancelled) {
                    c->error = "cancelled";
                } else if (error.code == NSURLErrorTimedOut) {
                    c->error = "request timed out";
                } else {
                    const char* desc = error.localizedDescription.UTF8String;
                    c->error = desc ? std::string(desc) : "request failed";
                }
            }
        }
    }
    st::audio::plat::setEvent(c->event);
}

@end

namespace st::audio {

struct HttpStream::Impl {
    explicit Impl(void* c) : cancel(c) {}
    ~Impl() { closeRequest(); }

    void* cancel = nullptr;
    uint64_t proxyGeneration = 0;
    bool openFlag = false;

    NSURLSession* session = nil;
    NSURLSessionDataTask* task = nil;
    std::shared_ptr<StreamCtx> ctx;

    int status = 0;
    std::string contentType;
    std::string finalUrl;
    int64_t contentLength = -1;
    std::map<std::string, std::string> headers;

    // Raw socket mode (Shoutcast v1 "ICY 200 OK").
    bool raw = false;
    int sock = -1;
    std::string pending;
    size_t pendingPos = 0;

    int redirects = 0;
    bool publicOnly = false;
    std::string checkedHost;
    uint64_t checkedAt = 0;
    bool checkedLocal = false;

    bool cancelled() const { return cancel && plat::isSet(cancel); }

    bool localHost(const std::string& host) {
        const uint64_t now = plat::tickMs();
        if (host == checkedHost && now - checkedAt <= kHostCheckMs) return checkedLocal;
        struct Check {
            void* done = plat::createEvent(true);
            std::atomic<bool> local{false};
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
        openFlag = false;
        if (ctx) {
            std::lock_guard<std::mutex> lock(ctx->mu);
            ctx->closed = true;
        }
        if (task) {
            [task cancel];
            task = nil;
        }
        if (session) {
            [session invalidateAndCancel];
            session = nil;
        }
        ctx.reset();
        if (sock >= 0) {
            ::close(sock);
            sock = -1;
        }
        raw = false;
        pending.clear();
        pendingPos = 0;
    }

    template <class Ready>
    int pumpSession(Ready ready) {
        uint64_t lastProgress = plat::tickMs();
        for (;;) {
            if (cancelled()) return 1;
            if (ready()) return 0;
            void* handles[2] = {ctx->event, cancel};
            plat::waitAny(handles, cancel ? 2 : 1, 500);
            if (cancelled()) return 1;
            if (ready()) return 0;
            const uint64_t now = plat::tickMs();
            if (now - lastProgress > kTimeoutMs + 10000) return 2;
        }
    }

    bool follow(const Request& r, const std::string& location, std::string& error) {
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

        UrlParts parts;
        if (!crackUrl(r.url, parts)) {
            error = "invalid URL";
            return false;
        }

        @autoreleasepool {
            NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:r.url.c_str()]];
            if (!nsUrl) {
                error = "invalid URL";
                return false;
            }
            NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
            req.HTTPMethod = @"GET";
            [req setValue:[NSString stringWithUTF8String:kUserAgent] forHTTPHeaderField:@"User-Agent"];
            if (r.icyMetadata) [req setValue:@"1" forHTTPHeaderField:@"Icy-MetaData"];
            if (r.rangeLength > 0) {
                const int64_t from = std::max<int64_t>(0, r.rangeOffset);
                NSString* range = [NSString stringWithFormat:@"bytes=%lld-%lld", static_cast<long long>(from),
                                                             static_cast<long long>(from + r.rangeLength - 1)];
                [req setValue:range forHTTPHeaderField:@"Range"];
            }

            proxyGeneration = proxy::generation();
            ctx = std::make_shared<StreamCtx>();
            ctx->allowAutoRedirect = !publicOnly;

            STHttpStreamDelegate* delegate = [[STHttpStreamDelegate alloc] init];
            delegate->_ctx = ctx;
            NSOperationQueue* queue = [[NSOperationQueue alloc] init];
            queue.maxConcurrentOperationCount = 1;
            session = [NSURLSession sessionWithConfiguration:makeSessionConfig() delegate:delegate delegateQueue:queue];
            task = [session dataTaskWithRequest:req];
            ctx->task = task;
            openFlag = true;
            [task resume];
        }

        const int w = pumpSession([&] {
            std::lock_guard<std::mutex> lock(ctx->mu);
            return ctx->headersDone || ctx->done;
        });
        if (w != 0) {
            error = w == 1 ? "cancelled" : "receive timed out";
            closeRequest();
            return false;
        }

        bool icyReject = false;
        bool hadDoneError = false;
        std::string doneError;
        {
            std::lock_guard<std::mutex> lock(ctx->mu);
            icyReject = ctx->icyReject;
            hadDoneError = ctx->done && !ctx->headersDone;
            doneError = ctx->error;
            status = ctx->status;
            contentType = ctx->contentType;
            contentLength = ctx->contentLength;
            if (!ctx->finalUrl.empty()) finalUrl = ctx->finalUrl;
            headers = ctx->headers;
        }

        if (hadDoneError) {
            closeRequest();
            if (icyReject && !parts.secure && !cancelled()) {
                return rawOpen(r, parts, error);
            }
            error = doneError.empty() ? "request failed" : doneError;
            return false;
        }

        if (publicOnly && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            if (const auto it = headers.find("location"); it != headers.end() && !it->second.empty()) {
                return follow(r, it->second, error);
            }
        }
        if (status < 200 || status >= 300) {
            error = std::format("HTTP {}", status);
            closeRequest();
            return false;
        }
        return true;
    }

    // ---- raw socket fallback for Shoutcast v1 ("ICY 200 OK") ------------------------------------------------------

    int waitSocket(short events, int timeoutMs) {
        pollfd pfds[2] = {{sock, events, 0}, {cancel ? plat::eventFd(cancel) : -1, POLLIN, 0}};
        const nfds_t nfds = (cancel && pfds[1].fd >= 0) ? 2 : 1;
        const auto deadline = plat::tickMs() + static_cast<uint64_t>(std::max(1, timeoutMs));
        for (;;) {
            if (cancelled()) return 1;
            const uint64_t now = plat::tickMs();
            if (now >= deadline) return 2;
            const int waitMs = static_cast<int>(std::min<uint64_t>(deadline - now, 500));
            const int r = ::poll(pfds, nfds, waitMs);
            if (r < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (nfds == 2 && (pfds[1].revents & POLLIN)) return 1;
            if (pfds[0].revents & (events | POLLERR | POLLHUP | POLLNVAL)) return 0;
        }
    }

    int64_t rawRecv(void* dst, size_t size, std::string& error) {
        if (pendingPos < pending.size()) {
            const size_t n = std::min(size, pending.size() - pendingPos);
            std::memcpy(dst, pending.data() + pendingPos, n);
            pendingPos += n;
            return static_cast<int64_t>(n);
        }
        for (;;) {
            const ssize_t r = ::recv(sock, dst, std::min<size_t>(size, 64 * 1024), 0);
            if (r >= 0) return static_cast<int64_t>(r);
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                error = std::format("socket read failed ({})", std::strerror(errno));
                return -1;
            }
            const int w = waitSocket(POLLIN, static_cast<int>(kTimeoutMs));
            if (w != 0) {
                error = w == 1 ? "cancelled" : w == 2 ? "read timed out" : "socket poll failed";
                return -1;
            }
        }
    }

    bool rawOpen(const Request& r, const UrlParts& u, std::string& error) {
        struct ConnResult {
            void* done = plat::createEvent(true);
            std::atomic<bool> abort{false};
            int fd = -1;
            std::string err;
            ~ConnResult() { plat::closeEvent(done); }
        };
        proxyGeneration = proxy::generation();
        auto res = std::make_shared<ConnResult>();
        std::thread([res, host = u.host, port = u.port] {
            res->fd = proxy::openConnection(host, port, static_cast<int>(kTimeoutMs), &res->abort, res->err);
            plat::setEvent(res->done);
        }).detach();
        void* handles[2] = {res->done, cancel};
        if (plat::waitAny(handles, cancel ? 2 : 1, plat::kInfinite) != 0) {
            res->abort.store(true);
            error = "cancelled";
            return false;
        }
        if (res->fd < 0) {
            error = res->err.empty() ? "connect failed" : res->err;
            return false;
        }
        sock = res->fd;
        fcntl(sock, F_SETFL, fcntl(sock, F_GETFL) | O_NONBLOCK);
        const int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);

        std::string hostHeader = u.host;
        if (u.port != 80) hostHeader += ":" + std::to_string(u.port);
        const std::string head = std::format(
            "GET {} HTTP/1.0\r\nHost: {}\r\nUser-Agent: {}\r\nAccept: */*\r\n{}Connection: close\r\n\r\n",
            u.pathQuery, hostHeader, kUserAgent, r.icyMetadata ? "Icy-MetaData: 1\r\n" : "");

        for (size_t sent = 0; sent < head.size();) {
            const ssize_t n = ::send(sock, head.data() + sent, head.size() - sent, 0);
            if (n > 0) {
                sent += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                const int w = waitSocket(POLLOUT, static_cast<int>(kTimeoutMs));
                if (w != 0) {
                    error = w == 1 ? "cancelled" : "send timed out";
                    closeRequest();
                    return false;
                }
            } else {
                error = "send failed";
                closeRequest();
                return false;
            }
        }

        std::string buf;
        size_t end = std::string::npos;
        while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
            char chunk[4096];
            const int64_t n = rawRecv(chunk, sizeof chunk, error);
            if (n <= 0 || buf.size() > kMaxRawHeader) {
                if (n == 0 || buf.size() > kMaxRawHeader) error = "invalid response";
                closeRequest();
                return false;
            }
            buf.append(chunk, static_cast<size_t>(n));
        }

        raw = true;
        openFlag = true;
        pending = buf.substr(end + 4);
        pendingPos = 0;
        const std::string headerBlock = buf.substr(0, end);
        size_t lineEnd = headerBlock.find("\r\n");
        const std::string statusLine = headerBlock.substr(0, lineEnd);
        if (statusLine.starts_with("ICY ")) {
            status = std::atoi(statusLine.c_str() + 4);
        } else if (statusLine.starts_with("HTTP/")) {
            const size_t sp = statusLine.find(' ');
            status = sp == std::string::npos ? 0 : std::atoi(statusLine.c_str() + sp + 1);
        }
        while (lineEnd != std::string::npos) {
            const size_t next = headerBlock.find("\r\n", lineEnd + 2);
            const std::string line = headerBlock.substr(lineEnd + 2, next == std::string::npos ? std::string::npos : next - lineEnd - 2);
            lineEnd = next;
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string value = line.substr(colon + 1);
            while (!value.empty() && value.front() == ' ') value.erase(value.begin());
            headers[lowerAscii(line.substr(0, colon))] = std::move(value);
        }
        if (auto it = headers.find("content-type"); it != headers.end()) contentType = it->second;
        if (auto it = headers.find("content-length"); it != headers.end()) {
            int64_t v = -1;
            std::from_chars(it->second.data(), it->second.data() + it->second.size(), v);
            contentLength = v;
        }
        if (status >= 300 && status < 400 && !headers["location"].empty()) {
            return follow(r, headers["location"], error);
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
HttpStream::~HttpStream() = default;

void HttpStream::setPublicOnly(bool on) { impl_->publicOnly = on; }
bool HttpStream::open(const Request& request, std::string& error) { return impl_->open(request, error); }
int HttpStream::status() const { return impl_->status; }
std::string HttpStream::contentType() const { return impl_->contentType; }
std::string HttpStream::finalUrl() const { return impl_->finalUrl; }
int64_t HttpStream::contentLength() const { return impl_->contentLength; }
void HttpStream::close() { impl_->closeRequest(); }

std::string HttpStream::header(const char* name) const {
    std::string key = lowerAscii(name ? name : "");
    const auto it = impl_->headers.find(key);
    return it == impl_->headers.end() ? std::string() : it->second;
}

int64_t HttpStream::read(void* dst, size_t size, std::string& error) {
    Impl& d = *impl_;
    if (!d.openFlag) {
        error = "not open";
        return -1;
    }
    if (d.proxyGeneration != proxy::generation()) {
        error = "the proxy setting changed";
        d.closeRequest();
        return -1;
    }
    if (d.raw) return d.rawRecv(dst, size, error);
    if (!d.ctx) {
        error = "not open";
        return -1;
    }

    auto hasDataOrDone = [&] {
        std::lock_guard<std::mutex> lock(d.ctx->mu);
        return (d.ctx->queued.size() > d.ctx->queuedPos) || d.ctx->done;
    };

    {
        std::lock_guard<std::mutex> lock(d.ctx->mu);
        if (d.ctx->queued.size() == d.ctx->queuedPos && !d.ctx->done && d.ctx->paused) {
            d.ctx->paused = false;
            [d.task resume];
        }
    }

    if (!hasDataOrDone()) {
        const int w = d.pumpSession(hasDataOrDone);
        if (w != 0) {
            error = w == 1 ? "cancelled" : "read timed out";
            d.closeRequest();
            return -1;
        }
    }

    std::lock_guard<std::mutex> lock(d.ctx->mu);
    const size_t avail = d.ctx->queued.size() - d.ctx->queuedPos;
    if (avail == 0) {
        if (!d.ctx->error.empty()) {
            error = d.ctx->error;
            d.closeRequest();
            return -1;
        }
        return 0;
    }
    const size_t n = std::min(size, avail);
    std::memcpy(dst, d.ctx->queued.data() + d.ctx->queuedPos, n);
    d.ctx->queuedPos += n;
    const size_t rem = d.ctx->queued.size() - d.ctx->queuedPos;
    if (rem == 0) {
        d.ctx->queued.clear();
        d.ctx->queuedPos = 0;
    }
    if (d.ctx->paused && rem < kMaxQueued / 2) {
        d.ctx->paused = false;
        [d.task resume];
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

}   // namespace st::audio
