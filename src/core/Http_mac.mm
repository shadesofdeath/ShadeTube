// macOS HTTP transport via NSURLSession (zero libcurl / OpenSSL dependency).
#include "core/Http.h"

#include "core/HttpInternal.h"
#include "core/Log.h"
#include "core/Proxy.h"

#import <CFNetwork/CFNetwork.h>
#import <Foundation/Foundation.h>
#import <Network/Network.h>
#include <YoutubeExplode/Exceptions.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

using YoutubeExplode::CancellationToken;
using YoutubeExplode::Exceptions::HttpRequestException;
using YoutubeExplode::Exceptions::OperationCanceledException;
using YoutubeExplode::Http::Headers;
using YoutubeExplode::Http::HttpRequest;
using YoutubeExplode::Http::HttpResponse;
using YoutubeExplode::Http::IHttpClient;

NSURLSessionConfiguration* makeSessionConfig(bool allowRedirectsProxy, std::chrono::milliseconds timeout) {
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    const NSTimeInterval secs = std::max(1.0, static_cast<double>(timeout.count()) / 1000.0);
    cfg.timeoutIntervalForRequest = secs;
    cfg.timeoutIntervalForResource = secs * 2.0;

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

    if (allowRedirectsProxy) {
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
    }
    return cfg;
}

class UrlSessionClient final : public IHttpClient {
public:
    HttpResponse send(const HttpRequest& request, const CancellationToken& ct) override {
        if (ct.isCancellationRequested() ||
            (st::http::detail::quitting() && st::http::detail::readOnly(request.method))) {
            throw OperationCanceledException();
        }
        @autoreleasepool {
            NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:request.url.c_str()]];
            if (!nsUrl) throw HttpRequestException("Invalid URL");

            NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
            req.HTTPMethod = [NSString stringWithUTF8String:(request.method.empty() ? "GET" : request.method.c_str())];
            for (const auto& [k, v] : request.headers) {
                NSString* nk = [NSString stringWithUTF8String:k.c_str()];
                NSString* nv = [NSString stringWithUTF8String:v.c_str()];
                if (nk && nv) [req setValue:nv forHTTPHeaderField:nk];
            }
            if (!request.body.empty()) {
                req.HTTPBody = [NSData dataWithBytes:request.body.data() length:request.body.size()];
            }

            NSURLSession* session = [NSURLSession sessionWithConfiguration:makeSessionConfig(true, std::chrono::seconds(20))];
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block NSData* respData = nil;
            __block NSURLResponse* respObj = nil;
            __block NSError* respErr = nil;

            NSURLSessionDataTask* task = [session dataTaskWithRequest:req
                                                    completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
                                                        respData = data;
                                                        respObj = response;
                                                        respErr = error;
                                                        dispatch_semaphore_signal(sem);
                                                    }];
            [task resume];
            while (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0) {
                if (ct.isCancellationRequested() ||
                    (st::http::detail::quitting() && st::http::detail::readOnly(request.method))) {
                    [task cancel];
                    [session invalidateAndCancel];
                    throw OperationCanceledException();
                }
            }
            [session finishTasksAndInvalidate];

            if (respErr) {
                if (respErr.code == NSURLErrorCancelled) throw OperationCanceledException();
                throw HttpRequestException(respErr.localizedDescription.UTF8String ?: "HTTP request failed");
            }

            HttpResponse out;
            if ([respObj isKindOfClass:[NSHTTPURLResponse class]]) {
                NSHTTPURLResponse* http = static_cast<NSHTTPURLResponse*>(respObj);
                out.statusCode = static_cast<int>(http.statusCode);
                for (id key in http.allHeaderFields) {
                    id val = http.allHeaderFields[key];
                    out.headers.emplace_back([key description].UTF8String ?: "", [val description].UTF8String ?: "");
                }
            }
            if (respData.length > 0) {
                out.body.assign(static_cast<const char*>(respData.bytes), respData.length);
            }
            return out;
        }
    }
};

} // namespace

namespace st::http {

bool simulatedOffline() {
    static const bool offline = [] {
        const char* v = std::getenv("SHADETUBE_OFFLINE");
        const bool on = v && v[0] == '1' && v[1] == '\0';
        if (on) ST_LOG_WARN("http", "SHADETUBE_OFFLINE: shared transport requests fail as if offline");
        return on;
    }();
    return offline;
}

std::shared_ptr<YoutubeExplode::Http::IHttpClient> client() {
    static const std::shared_ptr<YoutubeExplode::Http::IHttpClient> instance = std::make_shared<UrlSessionClient>();
    return instance;
}

void networkChanged() {}

void prepareCurl(void*, const std::string&) {}

namespace {
std::atomic<int> g_family{static_cast<int>(IpFamily::Any)};
}

IpFamily youtubeFamily() { return static_cast<IpFamily>(g_family.load(std::memory_order_relaxed)); }
void setYoutubeFamily(IpFamily family) { g_family.store(static_cast<int>(family), std::memory_order_relaxed); }
const char* familyName(IpFamily f) {
    return f == IpFamily::V4 ? "IPv4" : f == IpFamily::V6 ? "IPv6" : "any";
}
IpFamily familyOfUrl(std::string_view) { return IpFamily::Any; }

bool isLocalUrl(std::string_view url, bool resolve) {
    @autoreleasepool {
        std::string copy(url);
        NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:copy.c_str()]];
        NSString* host = u.host;
        if (!host) return false;
        return isLocalHost(host.UTF8String, resolve);
    }
}

HttpResponse getLimited(const std::string& url, const Limits& limits, const CancellationToken& ct) {
    std::string current = url;
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        if (ct.isCancellationRequested() || detail::quitting()) throw OperationCanceledException();
        if (limits.allowUrl && !limits.allowUrl(current)) throw RefusedUrl("URL refused by policy");

        HttpRequest req;
        req.method = "GET";
        req.url = current;
        req.headers.emplace_back("User-Agent", detail::kUserAgent);

        @autoreleasepool {
            NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:current.c_str()]];
            if (!nsUrl) throw std::runtime_error("Invalid URL");
            NSMutableURLRequest* urlReq = [NSMutableURLRequest requestWithURL:nsUrl];
            [urlReq setValue:[NSString stringWithUTF8String:detail::kUserAgent] forHTTPHeaderField:@"User-Agent"];

            const auto timeout = limits.timeout.count() > 0 ? limits.timeout : std::chrono::seconds(20);
            NSURLSession* session = [NSURLSession sessionWithConfiguration:makeSessionConfig(true, timeout)];
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block NSData* data = nil;
            __block NSURLResponse* response = nil;
            __block NSError* error = nil;
            NSURLSessionDataTask* task = [session dataTaskWithRequest:urlReq
                                                    completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
                                                        data = d;
                                                        response = r;
                                                        error = e;
                                                        dispatch_semaphore_signal(sem);
                                                    }];
            [task resume];
            while (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0) {
                if (ct.isCancellationRequested() || detail::quitting()) {
                    [task cancel];
                    [session invalidateAndCancel];
                    throw OperationCanceledException();
                }
            }
            [session finishTasksAndInvalidate];

            if (error) {
                if (error.code == NSURLErrorCancelled) throw OperationCanceledException();
                throw std::runtime_error(error.localizedDescription.UTF8String ?: "HTTP error");
            }

            HttpResponse out;
            if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                auto* http = static_cast<NSHTTPURLResponse*>(response);
                out.statusCode = static_cast<int>(http.statusCode);
                NSString* ctype = http.allHeaderFields[@"Content-Type"];
                std::string ctStr = ctype ? ctype.UTF8String : "";
                if (!ctStr.empty()) out.headers.emplace_back("Content-Type", ctStr);
                if (limits.accept && !ctStr.empty() && !limits.accept(ctStr)) {
                    throw std::runtime_error("Unsupported content type");
                }
            }
            if (limits.maxBytes > 0 && data.length > limits.maxBytes) {
                throw std::runtime_error("Response exceeded byte limit");
            }
            if (data.length > 0) out.body.assign(static_cast<const char*>(data.bytes), data.length);
            return out;
        }
    }
    throw std::runtime_error("Too many redirects");
}

} // namespace st::http

namespace YoutubeExplode::Http::detail {
std::shared_ptr<IHttpClient> createPlatformHttpClient(const HttpClientOptions&) {
    return st::http::client();
}
} // namespace YoutubeExplode::Http::detail
