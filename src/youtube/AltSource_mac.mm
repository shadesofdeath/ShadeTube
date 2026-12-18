#include "youtube/AltSourceMac.h"

#include "core/Http.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#import <CFNetwork/CFNetwork.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <mutex>

@interface STAltSessionDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, assign) BOOL followRedirects;
@property(nonatomic, assign) BOOL truncate;
@property(nonatomic, assign) std::size_t maxBody;
@property(nonatomic, assign) std::size_t maxErrorBody;
@property(nonatomic, assign) dispatch_semaphore_t doneSem;
@end

@implementation STAltSessionDelegate {
@public
    std::mutex _mu;
    st::youtube::alt::detail::MacResult _res;
    BOOL _stopAtCap;
    BOOL _headDone;
    BOOL _atCap;
    BOOL _tooLarge;
}

- (instancetype)init {
    if ((self = [super init])) {
        _stopAtCap = NO;
        _headDone = NO;
        _atCap = NO;
        _tooLarge = NO;
    }
    return self;
}

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completionHandler {
    (void)session;
    (void)task;
    (void)response;
    completionHandler(self.followRedirects ? request : nil);
}

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    std::lock_guard<std::mutex> lock(_mu);
    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
        NSHTTPURLResponse* http = static_cast<NSHTTPURLResponse*>(response);
        _res.status = static_cast<int>(http.statusCode);
        NSString* cr = http.allHeaderFields[@"Content-Range"];
        if (cr) _res.contentRange = st::toWide(cr.UTF8String ? cr.UTF8String : "");
        if (http.expectedContentLength >= 0) {
            _res.contentLength = static_cast<std::int64_t>(http.expectedContentLength);
        } else {
            NSString* cl = http.allHeaderFields[@"Content-Length"];
            if (cl) _res.contentLength = static_cast<std::int64_t>(cl.longLongValue);
        }
    }
    _headDone = YES;
    const bool ok = _res.status >= 200 && _res.status < 300;
    const std::size_t cap = ok ? self.maxBody : self.maxErrorBody;
    _stopAtCap = (self.truncate || !ok) ? YES : NO;
    if (!_stopAtCap && _res.contentLength > static_cast<std::int64_t>(cap)) {
        _tooLarge = YES;
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    std::lock_guard<std::mutex> lock(_mu);
    const bool ok = _res.status >= 200 && _res.status < 300;
    const std::size_t cap = ok ? self.maxBody : self.maxErrorBody;
    const std::size_t n = data.length;
    if (!_stopAtCap) {
        if (_res.body.size() + n > cap) {
            _tooLarge = YES;
            [dataTask cancel];
            return;
        }
        if (n > 0) {
            _res.body.append(static_cast<const char*>(data.bytes), n);
        }
        return;
    }
    const std::size_t room = cap > _res.body.size() ? cap - _res.body.size() : 0;
    const std::size_t take = std::min(n, room);
    if (take > 0) {
        _res.body.append(static_cast<const char*>(data.bytes), take);
    }
    if (_res.body.size() >= cap) {
        _atCap = YES;
        [dataTask cancel];
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    (void)session;
    (void)task;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (_tooLarge) {
            _res.outcome = st::youtube::alt::detail::MacResult::Outcome::Error;
            _res.errorMessage = "response too large";
        } else if (error && !_atCap) {
            if (error.code == NSURLErrorCancelled) {
                _res.outcome = st::youtube::alt::detail::MacResult::Outcome::Canceled;
            } else {
                const char* stage = _headDone ? "body" : (_res.status != 0 ? "receive" : "connect");
                _res.outcome = st::youtube::alt::detail::MacResult::Outcome::Unreachable;
                if (error.code == NSURLErrorTimedOut) {
                    _res.errorMessage = std::string("timed out (") + stage + ")";
                } else {
                    const char* desc = error.localizedDescription.UTF8String;
                    _res.errorMessage = std::string(stage) + " failed (" + (desc ? desc : "NSURLSession error") + ")";
                }
            }
        } else {
            _res.outcome = st::youtube::alt::detail::MacResult::Outcome::Ok;
        }
    }
    dispatch_semaphore_signal(self.doneSem);
}

@end

namespace st::youtube::alt::detail {

namespace {

NSURLSessionConfiguration* makeConfig(double timeoutSec) {
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.timeoutIntervalForRequest = std::max(0.5, timeoutSec);
    cfg.timeoutIntervalForResource = std::max(0.5, timeoutSec);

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

} // namespace

MacResult macPerform(const MacRequest& rq, const YoutubeExplode::CancellationToken& ct) {
    if (ct.isCancellationRequested()) {
        MacResult r;
        r.outcome = MacResult::Outcome::Canceled;
        return r;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto remainMs = std::chrono::duration_cast<std::chrono::milliseconds>(rq.deadline - now).count();
    if (remainMs <= 0) {
        MacResult r;
        r.outcome = MacResult::Outcome::Unreachable;
        r.errorMessage = "timed out (connect)";
        return r;
    }

    @autoreleasepool {
        NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:rq.url.c_str()]];
        if (!nsUrl || !nsUrl.host) {
            MacResult r;
            r.outcome = MacResult::Outcome::InvalidUrl;
            r.errorMessage = "invalid URL";
            return r;
        }

        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        req.HTTPMethod = [NSString stringWithUTF8String:(rq.method.empty() ? "GET" : rq.method.c_str())];
        [req setValue:@"Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0 Safari/537.36 ShadeTube/0.1"
            forHTTPHeaderField:@"User-Agent"];
        if (!rq.decompress) {
            [req setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
        }

        for (std::size_t at = 0; at < rq.headers.size();) {
            std::size_t end = rq.headers.find("\r\n", at);
            if (end == std::string::npos) end = rq.headers.size();
            const std::string line = rq.headers.substr(at, end - at);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = line.substr(0, colon);
                std::string val = line.substr(colon + 1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(0, 1);
                NSString* n = [NSString stringWithUTF8String:name.c_str()];
                NSString* v = [NSString stringWithUTF8String:val.c_str()];
                if (n && v) [req setValue:v forHTTPHeaderField:n];
            }
            at = end + 2;
        }

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        STAltSessionDelegate* delegate = [[STAltSessionDelegate alloc] init];
        delegate.followRedirects = rq.followRedirects ? YES : NO;
        delegate.truncate = rq.truncate ? YES : NO;
        delegate.maxBody = rq.maxBody;
        delegate.maxErrorBody = rq.maxErrorBody;
        delegate.doneSem = sem;

        const double timeoutSec = static_cast<double>(remainMs) / 1000.0;
        NSURLSession* session = [NSURLSession sessionWithConfiguration:makeConfig(timeoutSec)
                                                              delegate:delegate
                                                         delegateQueue:nil];
        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        [task resume];

        while (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC)) != 0) {
            if (ct.isCancellationRequested()) {
                [task cancel];
                [session invalidateAndCancel];
                MacResult r;
                r.outcome = MacResult::Outcome::Canceled;
                return r;
            }
            if (std::chrono::steady_clock::now() >= rq.deadline) {
                [task cancel];
                [session invalidateAndCancel];
                MacResult r;
                {
                    std::lock_guard<std::mutex> lock(delegate->_mu);
                    const char* stage = delegate->_headDone ? "body" : (delegate->_res.status != 0 ? "receive" : "connect");
                    r.errorMessage = std::string("timed out (") + stage + ")";
                }
                r.outcome = MacResult::Outcome::Unreachable;
                return r;
            }
        }
        [session finishTasksAndInvalidate];

        std::lock_guard<std::mutex> lock(delegate->_mu);
        return std::move(delegate->_res);
    }
}

} // namespace st::youtube::alt::detail
