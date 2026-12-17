// ProgressiveBuffer on macOS: NSURLSession range requests and mmap()ed backing files (see ProgressiveBuffer.h).
#include "audio/ProgressiveBuffer.h"

#include "audio/Platform.h"
#include "core/Http.h"
#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#import <CFNetwork/CFNetwork.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace st::audio {

namespace {

constexpr int64_t kChunk = 1 << 20;   // bytes per range request (as in ProgressiveBuffer.cpp)

constexpr char kUserAgent[] =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0 Safari/537.36 "
    "ShadeTube/0.1";

// googlevideo: `&range=a-b` query parameter (what YouTube's own players use).
std::string withRangeParam(const std::string& url, int64_t first, int64_t last) {
    const auto q = url.find('?');
    std::string out = q == std::string::npos ? url + "?" : url.substr(0, q + 1);
    bool any = false;
    if (q != std::string::npos) {
        size_t pos = q + 1;
        while (pos <= url.size()) {
            size_t amp = url.find('&', pos);
            if (amp == std::string::npos) amp = url.size();
            const std::string param = url.substr(pos, amp - pos);
            if (!param.empty() && param.rfind("range=", 0) != 0) {
                if (any) out.push_back('&');
                out += param;
                any = true;
            }
            pos = amp + 1;
        }
    }
    if (any) out.push_back('&');
    out += "range=" + std::to_string(first) + "-" + std::to_string(last);
    return out;
}

std::string hostOf(const std::string& url) {
    size_t a = url.find("://");
    a = a == std::string::npos ? 0 : a + 3;
    const size_t b = url.find_first_of("/?#", a);
    std::string host = url.substr(a, b == std::string::npos ? std::string::npos : b - a);
    if (const auto at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    return host;
}

int64_t toInt(std::string_view s) {
    int64_t v = -1;
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    std::from_chars(s.data(), s.data() + s.size(), v);
    return v;
}

NSURLSessionConfiguration* makeSessionConfig() {
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.timeoutIntervalForRequest = 15.0;
    cfg.timeoutIntervalForResource = 600.0;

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

struct FetchCallback {
    virtual ~FetchCallback() = default;
    virtual bool onResponse(NSURLResponse* response) = 0;
    virtual bool onData(const uint8_t* bytes, size_t n) = 0;
    virtual void onComplete(NSError* err) = 0;
};

}   // namespace

struct ProgressiveBuffer::HttpState {
    std::string url;
    std::string userAgent;
    bool secure = false;
    bool googlevideo = false;
    uint64_t proxyGeneration = 0;
    NSURLSessionConfiguration* config = nil;

    HttpState() = default;
    HttpState(const HttpState&) = delete;
    HttpState& operator=(const HttpState&) = delete;
    bool stale() const { return proxyGeneration != proxy::generation(); }

    // Nested in HttpState (member of ProgressiveBuffer) so it accesses ProgressiveBuffer internals cleanly.
    struct FetchCtx final : public FetchCallback {
        ProgressiveBuffer* self = nullptr;
        HttpState* http = nullptr;
        bool side = false;
        bool probe = false;
        bool useParam = false;
        int64_t start = 0;
        int64_t end = 0;

        std::mutex mu;
        int64_t pos = 0;
        int64_t limit = 0;
        int64_t got = 0;
        int status = 0;
        std::string contentRange;
        int64_t contentLength = -1;
        bool checked = false;
        bool stopped = false;
        bool aborted = false;
        bool finished = false;
        Fetch result = Fetch::Ok;
        std::string error;
        void* doneEvent = nullptr;

        FetchCtx() : doneEvent(plat::createEvent(true)) {}
        ~FetchCtx() {
            if (doneEvent) plat::closeEvent(doneEvent);
        }

        bool evaluateHeadersLocked(NSHTTPURLResponse* resp) {
            if (checked) return !stopped;
            checked = true;
            ProgressiveBuffer& b = *self;
            status = static_cast<int>(resp ? resp.statusCode : 0);
            if (resp) {
                for (id k in resp.allHeaderFields) {
                    NSString* key = [[k description] lowercaseString];
                    id val = resp.allHeaderFields[k];
                    if ([key isEqualToString:@"content-range"]) {
                        contentRange = [val description].UTF8String ?: "";
                    } else if ([key isEqualToString:@"content-length"]) {
                        contentLength = toInt([val description].UTF8String ?: "");
                    }
                }
                if (contentLength < 0 && resp.expectedContentLength >= 0) {
                    contentLength = static_cast<int64_t>(resp.expectedContentLength);
                }
            }
            if (status == 403 || status == 404 || status == 410) {
                error = std::format("HTTP {} (stream URL expired?)", status);
                b.expired_.store(true);
                result = Fetch::Fatal;
                stopped = true;
                return false;
            }
            if (status != 200 && status != 206) {
                error = std::format("HTTP {}", status);
                result = status == 416 ? Fetch::Fatal : Fetch::Retry;
                stopped = true;
                return false;
            }
            const bool wholeBody = status == 200 && !useParam;
            if (wholeBody && start > 0) {
                error = "server does not support range requests";
                result = Fetch::Fatal;
                stopped = true;
                return false;
            }
            if (b.allocated_ <= 0) {
                int64_t total = -1;
                if (const auto slash = contentRange.rfind('/'); status == 206 && slash != std::string::npos)
                    total = toInt(std::string_view(contentRange).substr(slash + 1));
                if (total <= 0) total = contentLength;
                if (total <= 0) {
                    error = "unknown content length";
                    result = Fetch::Fatal;
                    stopped = true;
                    return false;
                }
                if (!b.allocate(total)) {
                    result = Fetch::Cancelled;
                    stopped = true;
                    return false;
                }
            }
            limit = wholeBody ? b.allocated_ : std::min(probe ? start + kChunk : end, b.allocated_);
            return true;
        }

        bool onResponse(NSURLResponse* response) {
            std::lock_guard<std::mutex> lock(mu);
            if (aborted || self->cancelled_.load()) {
                stopped = true;
                result = Fetch::Cancelled;
                return false;
            }
            NSHTTPURLResponse* httpResp =
                [response isKindOfClass:[NSHTTPURLResponse class]] ? static_cast<NSHTTPURLResponse*>(response) : nil;
            return evaluateHeadersLocked(httpResp);
        }

        // Returns false when caller should cancel task immediately.
        bool onData(const uint8_t* bytes, size_t n) {
            std::lock_guard<std::mutex> lock(mu);
            if (aborted || stopped) return false;
            ProgressiveBuffer& b = *self;
            if (http->stale()) {
                stopped = true;
                result = Fetch::Restart;
                return false;
            }
            size_t done = 0;
            while (done < n) {
                int64_t nextLim = 0;
                {
                    std::lock_guard<std::mutex> bLock(b.mutex_);
                    if (!side && b.restart_) {
                        stopped = true;
                        result = Fetch::Restart;
                        return false;
                    }
                    nextLim = std::min(limit, b.nextRangeStartLocked(pos));
                }
                if (pos >= nextLim) {
                    stopped = true;
                    result = Fetch::Ok;
                    return false;
                }
                const size_t k = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(n - done), nextLim - pos));
                std::memcpy(b.data_ + pos, bytes + done, k);
                {
                    std::lock_guard<std::mutex> bLock(b.mutex_);
                    b.addRangeLocked(pos, pos + static_cast<int64_t>(k));
                    if (!side) b.reqPos_ = pos + static_cast<int64_t>(k);
                }
                pos += static_cast<int64_t>(k);
                got += static_cast<int64_t>(k);
                b.downloaded_.fetch_add(static_cast<int64_t>(k));
                b.cv_.notify_all();
                done += k;
                if (b.cancelled_.load()) {
                    stopped = true;
                    result = Fetch::Cancelled;
                    return false;
                }
            }
            return true;
        }

        void onComplete(NSError* err) {
            {
                std::lock_guard<std::mutex> lock(mu);
                finished = true;
                if (!stopped && !aborted) {
                    if (err) {
                        if (err.code == NSURLErrorCancelled) {
                            result = Fetch::Cancelled;
                        } else {
                            const char* desc = err.localizedDescription.UTF8String;
                            error = desc ? std::string("download: ") + desc : "download failed";
                            result = Fetch::Retry;
                        }
                    } else if (!checked) {
                        evaluateHeadersLocked(nil);
                    } else {
                        int64_t nextLim = 0;
                        {
                            std::lock_guard<std::mutex> bLock(self->mutex_);
                            nextLim = std::min(limit, self->nextRangeStartLocked(pos));
                        }
                        if (pos < nextLim) {
                            error = "connection closed early";
                            result = Fetch::Retry;
                        }
                    }
                }
            }
            plat::setEvent(doneEvent);
        }
    };
};

}   // namespace st::audio

@interface STProgressiveFetchDelegate : NSObject <NSURLSessionDataDelegate> {
@public
    std::shared_ptr<st::audio::FetchCallback> _ctx;
}
@end

@implementation STProgressiveFetchDelegate

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    (void)dataTask;
    auto c = _ctx;
    if (!c || !c->onResponse(response)) {
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    auto c = _ctx;
    if (!c || data.length == 0) return;
    if (!c->onData(static_cast<const uint8_t*>(data.bytes), data.length)) {
        [dataTask cancel];
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    (void)session;
    (void)task;
    if (auto c = _ctx) c->onComplete(error);
}

@end

namespace st::audio {

bool ProgressiveBuffer::stale(const HttpState& http) { return http.stale(); }

bool ProgressiveBuffer::copyMapped(void* dst, const uint8_t* src, size_t n) { return plat::guardedCopy(dst, src, n); }

std::shared_ptr<ProgressiveBuffer::HttpState> ProgressiveBuffer::connect() {
    if (!url_.starts_with("http://") && !url_.starts_with("https://")) {
        fail("invalid URL", true);
        return nullptr;
    }
    @autoreleasepool {
        auto http = std::make_shared<HttpState>();
        http->url = url_;
        http->secure = url_.starts_with("https://");
        http->googlevideo = hostOf(url_).find("googlevideo.com") != std::string::npos;
        if (!userAgent_.empty()) {
            for (const wchar_t c : userAgent_) http->userAgent.push_back(static_cast<char>(c));
        } else {
            http->userAgent = kUserAgent;
        }
        http->proxyGeneration = proxy::generation();
        http->config = makeSessionConfig();
        return http;
    }
}

// ---- backing store ------------------------------------------------------------------------------------------------

void ProgressiveBuffer::unmap() {
    if (mapped_ && data_) munmap(data_, static_cast<size_t>(allocated_));
    mapping_ = file_ = nullptr;
    mapped_ = false;
}

bool ProgressiveBuffer::mapTemporary(int64_t length) {
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) return false;
    int fd = open(dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        std::string pattern = (dir / "ShadeTube-stream-XXXXXX").string();
        fd = mkostemp(pattern.data(), O_CLOEXEC);
        if (fd >= 0) unlink(pattern.c_str());
    }
    if (fd < 0) return false;
    void* view = MAP_FAILED;
    int err = posix_fallocate(fd, 0, static_cast<off_t>(length));
    if (err == 0) {
        view = mmap(nullptr, static_cast<size_t>(length), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (view == MAP_FAILED) err = errno;
    }
    close(fd);
    if (view == MAP_FAILED) {
        ST_LOG_WARN("audio", "temporary file mapping failed ({}): buffering in memory", std::strerror(err));
        return false;
    }
    std::lock_guard lock(mutex_);
    data_ = static_cast<uint8_t*>(view);
    mapped_ = true;
    allocated_ = length;
    length_.store(length, std::memory_order_release);
    if (memCounter_) memCounter_->fetch_add(length);
    counted_ = true;
    ST_LOG_DEBUG("audio", "stream ({} KB) buffered in a temporary file", length >> 10);
    cv_.notify_all();
    return true;
}

bool ProgressiveBuffer::mapLocal(void* file, int64_t length) {
    if (length <= 0) return false;
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(file));
    void* view = mmap(nullptr, static_cast<size_t>(length), PROT_READ, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) return false;
    madvise(view, static_cast<size_t>(length), MADV_SEQUENTIAL);
    std::lock_guard lock(mutex_);
    data_ = static_cast<uint8_t*>(view);
    mapped_ = true;
    allocated_ = length;
    length_.store(length, std::memory_order_release);
    addRangeLocked(0, length);
    downloaded_.store(length);
    cv_.notify_all();
    return true;
}

void ProgressiveBuffer::runLocal() {
    const std::string path = toUtf8(localPath_);
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fail("cannot open " + path, false);
        return;
    }
    struct stat st{};
    const int64_t size = fstat(fd, &st) == 0 ? static_cast<int64_t>(st.st_size) : 0;
    if (mapLocal(reinterpret_cast<void*>(static_cast<intptr_t>(fd)), size)) {
        close(fd);
        return;
    }
    if (allocate(size)) {
        int64_t pos = 0;
        while (pos < size && !cancelled_.load()) {
            const size_t want = static_cast<size_t>(std::min<int64_t>(kChunk, size - pos));
            const ssize_t got = pread(fd, data_ + pos, want, static_cast<off_t>(pos));
            if (got <= 0) {
                if (got < 0 && errno == EINTR) continue;
                fail("read error: " + path, false);
                break;
            }
            {
                std::lock_guard lock(mutex_);
                addRangeLocked(pos, pos + got);
            }
            pos += got;
            downloaded_.store(pos);
            cv_.notify_all();
        }
    }
    close(fd);
}

// ---- requests -----------------------------------------------------------------------------------------------------

ProgressiveBuffer::Fetch ProgressiveBuffer::fetch(HttpState& http, int64_t start, int64_t end, bool side, int64_t& got,
                                                  std::string& error) {
    got = 0;
    if (http.stale()) return Fetch::Restart;
    const bool probe = end < 0;
    const bool useParam = http.googlevideo && !probe;
    const std::string url = useParam ? withRangeParam(http.url, start, end - 1) : http.url;

    @autoreleasepool {
        NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
        if (!nsUrl) {
            error = "invalid URL";
            return Fetch::Fatal;
        }
        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        req.HTTPMethod = @"GET";
        if (!http.userAgent.empty()) {
            NSString* ua = [NSString stringWithUTF8String:http.userAgent.c_str()];
            if (ua) [req setValue:ua forHTTPHeaderField:@"User-Agent"];
        }
        if (!useParam) {
            const int64_t last = probe ? start + kChunk - 1 : end - 1;
            NSString* range = [NSString stringWithFormat:@"bytes=%lld-%lld", static_cast<long long>(start), static_cast<long long>(last)];
            [req setValue:range forHTTPHeaderField:@"Range"];
        }

        auto ctx = std::make_shared<HttpState::FetchCtx>();
        ctx->self = this;
        ctx->http = &http;
        ctx->side = side;
        ctx->probe = probe;
        ctx->useParam = useParam;
        ctx->start = start;
        ctx->end = end;
        ctx->pos = start;

        STProgressiveFetchDelegate* delegate = [[STProgressiveFetchDelegate alloc] init];
        delegate->_ctx = ctx;

        NSOperationQueue* queue = [[NSOperationQueue alloc] init];
        queue.maxConcurrentOperationCount = 1;
        NSURLSession* session = [NSURLSession sessionWithConfiguration:http.config delegate:delegate delegateQueue:queue];
        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        [task resume];

        void* const wakeEvent = side ? cancelEvent_ : attention_;
        void* events[2] = {ctx->doneEvent, wakeEvent};
        Fetch result = Fetch::Ok;
        bool abortNow = false;
        for (;;) {
            if (cancelled_.load()) {
                result = Fetch::Cancelled;
                abortNow = true;
                break;
            }
            if (http.stale()) {
                result = Fetch::Restart;
                abortNow = true;
                break;
            }
            if (!side) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (restart_) {
                    result = Fetch::Restart;
                    abortNow = true;
                    break;
                }
            }
            const int w = plat::waitAny(events, 2, 1000);
            if (w == 0) break;
            if (w == 1 && !side) {
                plat::consumeEvent(attention_);
            }
        }

        if (abortNow) {
            std::lock_guard<std::mutex> lock(ctx->mu);
            ctx->aborted = true;
            ctx->stopped = true;
            ctx->result = result;
            got = ctx->got;
            [task cancel];
            [session invalidateAndCancel];
            return result;
        }

        [session finishTasksAndInvalidate];
        std::lock_guard<std::mutex> lock(ctx->mu);
        got = ctx->got;
        result = ctx->result;
        if (result == Fetch::Retry || result == Fetch::Fatal) error = ctx->error;
        return result;
    }
}

}   // namespace st::audio
