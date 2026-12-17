#include "app/MacHelpers.h"

#include "app/AppContext.h"
#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/HttpInternal.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CFNetwork/CFNetwork.h>
#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>
#import <Network/Network.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr NSEventSubtype kWakeSubtype = static_cast<NSEventSubtype>(0);
constexpr NSInteger kWakeMarker = 0x5354574B; // 'STWK'

NSURLSessionConfiguration* makeSessionConfig(NSTimeInterval requestTimeoutSec, NSTimeInterval resourceTimeoutSec) {
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.timeoutIntervalForRequest = requestTimeoutSec;
    cfg.timeoutIntervalForResource = resourceTimeoutSec;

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
        NSString* host = [NSString stringWithUTF8String:p.host.c_str()] ?: @"";
        NSNumber* port = @(p.port);
        if (p.mode == st::proxy::Mode::Http) {
            cfg.connectionProxyDictionary = @{
                (__bridge NSString*)kCFNetworkProxiesHTTPEnable : @YES,
                (__bridge NSString*)kCFNetworkProxiesHTTPProxy : host,
                (__bridge NSString*)kCFNetworkProxiesHTTPPort : port,
                (__bridge NSString*)kCFNetworkProxiesHTTPSEnable : @YES,
                (__bridge NSString*)kCFNetworkProxiesHTTPSProxy : host,
                (__bridge NSString*)kCFNetworkProxiesHTTPSPort : port,
            };
        } else {
            cfg.connectionProxyDictionary = @{
                (__bridge NSString*)kCFNetworkProxiesSOCKSEnable : @YES,
                (__bridge NSString*)kCFNetworkProxiesSOCKSProxy : host,
                (__bridge NSString*)kCFNetworkProxiesSOCKSPort : port,
            };
        }
    }
    return cfg;
}

std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return std::string(s);
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool isRedirectCode(NSInteger code) {
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}

id g_themeObserver = nil;
id g_motionObserver = nil;

} // namespace

// Delegate for streaming podcast GET requests.
@interface STPodcastSessionDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, assign) int maxRedirects;
@property(nonatomic, assign) bool useAllowFilter;
@property(nonatomic, copy) BOOL (^allowUrlBlock)(NSString* url);
@property(nonatomic, copy) void (^onHeaders)(NSHTTPURLResponse* resp, NSString* redirectLocation);
@property(nonatomic, copy) void (^onData)(NSData* data);
@property(nonatomic, copy) void (^onComplete)(NSError* error);
@end

@implementation STPodcastSessionDelegate {
    int _redirectCount;
}

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completionHandler {
    (void)session;
    (void)task;
    if (self.useAllowFilter) {
        // Handled hop-by-hop by caller so SSRF allowUrl runs cleanly before following.
        if (self.onHeaders) {
            NSString* loc = response.allHeaderFields[@"Location"];
            self.onHeaders(response, loc);
        }
        completionHandler(nil);
        return;
    }
    if (_redirectCount >= self.maxRedirects) {
        completionHandler(nil);
        return;
    }
    NSString* scheme = request.URL.scheme.lowercaseString;
    if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) {
        completionHandler(nil);
        return;
    }
    ++_redirectCount;
    completionHandler(request);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    (void)dataTask;
    if ([response isKindOfClass:[NSHTTPURLResponse class]] && self.onHeaders) {
        self.onHeaders((NSHTTPURLResponse*)response, nil);
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveData:(NSData*)data {
    (void)session;
    (void)dataTask;
    if (self.onData && data.length > 0) self.onData(data);
}

- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
    (void)session;
    (void)task;
    if (self.onComplete) self.onComplete(error);
}

@end

// Delegate for bounded radio-browser HTTP GET requests.
@interface STRadioSessionDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, assign) NSUInteger maxBytes;
@property(nonatomic, assign) int maxRedirects;
@property(nonatomic, assign) bool tooLarge;
@property(nonatomic, assign) bool badRedirectScheme;
@property(nonatomic, strong) NSMutableData* buffer;
@property(nonatomic, strong) NSHTTPURLResponse* httpResponse;
@property(nonatomic, strong) NSError* finalError;
@property(nonatomic, strong) dispatch_semaphore_t doneSem;
@end

@implementation STRadioSessionDelegate {
    int _redirectCount;
}

- (instancetype)init {
    if ((self = [super init])) {
        _buffer = [NSMutableData new];
        _doneSem = dispatch_semaphore_create(0);
    }
    return self;
}

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completionHandler {
    (void)session;
    (void)response;
    NSString* scheme = request.URL.scheme.lowercaseString;
    if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) {
        self.badRedirectScheme = true;
        [task cancel];
        completionHandler(nil);
        return;
    }
    if (_redirectCount >= self.maxRedirects) {
        [task cancel];
        completionHandler(nil);
        return;
    }
    ++_redirectCount;
    completionHandler(request);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
        self.httpResponse = (NSHTTPURLResponse*)response;
    }
    if (response.expectedContentLength > 0 && static_cast<NSUInteger>(response.expectedContentLength) > self.maxBytes) {
        self.tooLarge = true;
        [dataTask cancel];
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveData:(NSData*)data {
    (void)session;
    if (self.buffer.length + data.length > self.maxBytes) {
        self.tooLarge = true;
        [dataTask cancel];
        return;
    }
    [self.buffer appendData:data];
}

- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
    (void)session;
    (void)task;
    self.finalError = error;
    dispatch_semaphore_signal(self.doneSem);
}

@end

namespace st::app::mac {

std::wstring userSpecialDir(SpecialDir dir) {
    @autoreleasepool {
        NSSearchPathDirectory sd = NSDocumentDirectory;
        switch (dir) {
        case SpecialDir::Music: sd = NSMusicDirectory; break;
        case SpecialDir::Documents: sd = NSDocumentDirectory; break;
        case SpecialDir::Pictures: sd = NSPicturesDirectory; break;
        case SpecialDir::Downloads: sd = NSDownloadsDirectory; break;
        }
        NSArray<NSString*>* dirs = NSSearchPathForDirectoriesInDomains(sd, NSUserDomainMask, YES);
        if (dirs.count > 0 && dirs.firstObject.UTF8String) return toWide(dirs.firstObject.UTF8String);
    }
    return {};
}

std::wstring userRealName() {
    @autoreleasepool {
        NSString* s = NSFullUserName();
        if (!s || s.length == 0) s = NSUserName();
        if (s && s.UTF8String) return toWide(s.UTF8String);
    }
    return L"ShadeTube";
}

void quitCocoaApp() {
    if (auto& quit = ctx().quitApp) {
        quit();
        return;
    }
    @autoreleasepool {
        [NSApp terminate:nil];
    }
}

bool systemUsesLightTheme() {
    @autoreleasepool {
        if (NSApp) {
            NSAppearance* app = NSApp.effectiveAppearance ?: [NSAppearance currentDrawingAppearance];
            if (app) {
                NSAppearanceName best = [app bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
                return ![best isEqualToString:NSAppearanceNameDarkAqua];
            }
        }
        NSString* style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
        return !(style && [style.lowercaseString isEqualToString:@"dark"]);
    }
}

void installSystemObservers(std::function<void()> onThemeChanged, std::function<void()> onMotionChanged) {
    removeSystemObservers();
    @autoreleasepool {
        auto themeCb = std::make_shared<std::function<void()>>(std::move(onThemeChanged));
        auto motionCb = std::make_shared<std::function<void()>>(std::move(onMotionChanged));

        g_themeObserver = [[NSDistributedNotificationCenter defaultCenter]
            addObserverForName:@"AppleInterfaceThemeChangedNotification"
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                        Dispatcher::post([themeCb] {
                            if (*themeCb) (*themeCb)();
                        });
                    }];

        g_motionObserver = [[NSWorkspace sharedWorkspace].notificationCenter
            addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                        Dispatcher::post([motionCb] {
                            if (*motionCb) (*motionCb)();
                        });
                    }];
    }
}

void removeSystemObservers() {
    @autoreleasepool {
        if (g_themeObserver) {
            [[NSDistributedNotificationCenter defaultCenter] removeObserver:g_themeObserver];
            g_themeObserver = nil;
        }
        if (g_motionObserver) {
            [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:g_motionObserver];
            g_motionObserver = nil;
        }
    }
}

void wakeEventLoop() {
    @autoreleasepool {
        if (!NSApp) return;
        NSEvent* ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                          location:NSZeroPoint
                                     modifierFlags:0
                                         timestamp:0
                                      windowNumber:0
                                           context:nil
                                           subtype:kWakeSubtype
                                             data1:kWakeMarker
                                             data2:0];
        if (ev) [NSApp postEvent:ev atStart:NO];
    }
}

void pumpAppEvents(double timeoutMs, bool wait) {
    @autoreleasepool {
        auto dispatchEvent = [](NSEvent* ev) {
            if (!ev) return;
            if (ev.type == NSEventTypeApplicationDefined && ev.subtype == kWakeSubtype && ev.data1 == kWakeMarker) return;
            [NSApp sendEvent:ev];
        };

        if (NSApp) {
            for (int i = 0; i < 64; ++i) {
                NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                 untilDate:nil
                                                    inMode:NSDefaultRunLoopMode
                                                 dequeue:YES];
                if (!ev) break;
                dispatchEvent(ev);
            }
        }
        for (int i = 0; i < 64; ++i) {
            if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true) != kCFRunLoopRunHandledSource) break;
        }
        if (wait) {
            const double sec = std::clamp(timeoutMs / 1000.0, 0.0, 60.0);
            if (NSApp) {
                NSDate* until = [NSDate dateWithTimeIntervalSinceNow:sec];
                if (NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                     untilDate:until
                                                        inMode:NSDefaultRunLoopMode
                                                     dequeue:YES]) {
                    dispatchEvent(ev);
                    for (int i = 0; i < 64; ++i) {
                        NSEvent* next = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                           untilDate:nil
                                                              inMode:NSDefaultRunLoopMode
                                                           dequeue:YES];
                        if (!next) break;
                        dispatchEvent(next);
                    }
                }
                [NSApp updateWindows];
            } else {
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, sec, true);
            }
            for (int i = 0; i < 64; ++i) {
                if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true) != kCFRunLoopRunHandledSource) break;
            }
        }
    }
}

bool appInView() {
    @autoreleasepool {
        if (!NSApp) return false;
        if ([NSApp isActive]) return true;
        for (NSWindow* w in [NSApp windows]) {
            if (w.isKeyWindow) return true;
            if (w.isVisible && !w.isMiniaturized && [w.title isEqualToString:@"ShadeTube Mini"]) return true;
        }
        return false;
    }
}

std::string collationKey(std::wstring_view text, std::string_view locale) {
    if (text.empty()) return {};
    static std::mutex mutex;
    static std::unordered_map<std::string, CollatorRef> collators;

    CollatorRef collator = nullptr;
    {
        std::lock_guard lock(mutex);
        const std::string keyLocale(locale);
        auto [it, added] = collators.try_emplace(keyLocale, nullptr);
        if (added) {
            LocaleRef locRef = nullptr;
            if (!keyLocale.empty()) {
                std::string posixLoc = keyLocale;
                std::replace(posixLoc.begin(), posixLoc.end(), '-', '_');
                LocaleRefFromLocaleString(posixLoc.c_str(), &locRef);
            }
            const UCCollateOptions opts = kUCCollateComposeInsensitiveMask |
                                          kUCCollateWidthInsensitiveMask |
                                          kUCCollateCaseInsensitiveMask |
                                          kUCCollateDigitsAsNumberMask |
                                          kUCCollateDigitsOverrideMask;
            CollatorRef c = nullptr;
            if (UCCreateCollator(locRef, 0, opts, &c) == noErr && c) {
                it->second = c;
            }
        }
        collator = it->second;
    }
    if (!collator) return {};

    std::u16string units;
    units.reserve(text.size());
    for (const wchar_t ch : text) {
        const uint32_t cp = static_cast<uint32_t>(ch);
        if (cp >= 0x10000 && cp <= 0x10FFFF) {
            units.push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
            units.push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
        } else {
            units.push_back(static_cast<char16_t>(cp));
        }
    }
    std::vector<UCCollationValue> values(units.size() * 4 + 32);
    ItemCount actual = 0;
    OSStatus st = UCGetCollationKey(collator,
                                    reinterpret_cast<const UniChar*>(units.data()),
                                    units.size(),
                                    values.size(),
                                    &actual,
                                    values.data());
    if (st == kUCOutputBufferTooSmall && actual > values.size()) {
        values.resize(actual);
        st = UCGetCollationKey(collator,
                               reinterpret_cast<const UniChar*>(units.data()),
                               units.size(),
                               values.size(),
                               &actual,
                               values.data());
    }
    if (st != noErr) return {};
    std::string out;
    out.reserve(actual * 4);
    for (ItemCount i = 0; i < actual; ++i) {
        const uint32_t v = values[i];
        out.push_back(static_cast<char>((v >> 24) & 0xFF));
        out.push_back(static_cast<char>((v >> 16) & 0xFF));
        out.push_back(static_cast<char>((v >> 8) & 0xFF));
        out.push_back(static_cast<char>(v & 0xFF));
    }
    return out;
}

bool queryMetered() {
    struct State {
        std::atomic<bool> metered{false};
        std::atomic<bool> ready{false};
        nw_path_monitor_t monitor = nullptr;
        dispatch_queue_t queue = nullptr;
        dispatch_semaphore_t firstSem = nullptr;
    };
    static State* s = []() {
        auto* st = new State();
        st->firstSem = dispatch_semaphore_create(0);
        st->queue = dispatch_queue_create("io.github.shadesofdeath.ShadeTube.metered", DISPATCH_QUEUE_SERIAL);
        st->monitor = nw_path_monitor_create();
        nw_path_monitor_set_queue(st->monitor, st->queue);
        nw_path_monitor_set_update_handler(st->monitor, ^(nw_path_t path) {
            const bool exp = nw_path_is_expensive(path) || nw_path_is_constrained(path);
            st->metered.store(exp, std::memory_order_relaxed);
            if (!st->ready.exchange(true)) dispatch_semaphore_signal(st->firstSem);
        });
        nw_path_monitor_start(st->monitor);
        return st;
    }();
    if (!s->ready.load(std::memory_order_acquire)) {
        dispatch_semaphore_wait(s->firstSem, dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC));
    }
    return s->metered.load(std::memory_order_relaxed);
}

std::string countryName(std::string_view isoCode) {
    if (isoCode.empty()) return {};
    @autoreleasepool {
        NSString* code = [[NSString alloc] initWithBytes:isoCode.data() length:isoCode.size() encoding:NSUTF8StringEncoding];
        if (!code) return {};
        NSString* name = [[NSLocale currentLocale] localizedStringForCountryCode:code];
        return (name && name.UTF8String) ? std::string(name.UTF8String) : std::string();
    }
}

RadioHttpResult radioHttpGet(const std::string& url,
                             const std::string& userAgent,
                             size_t maxBodyBytes,
                             int maxRedirects,
                             std::chrono::steady_clock::time_point deadline,
                             const std::function<bool()>& isCancelled) {
    RadioHttpResult out;
    if (isCancelled && isCancelled()) {
        out.status = RadioHttpResult::Status::Canceled;
        return out;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        out.status = RadioHttpResult::Status::Unreachable;
        out.message = "timed out (connect)";
        return out;
    }
    @autoreleasepool {
        NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()] ?: @""];
        NSString* scheme = nsUrl.scheme.lowercaseString;
        if (!nsUrl || (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"])) {
            out.status = RadioHttpResult::Status::Error;
            out.message = "invalid URL";
            return out;
        }
        const auto leftMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const NSTimeInterval timeoutSec = std::clamp(static_cast<double>(leftMs) / 1000.0, 0.1, 60.0);

        STRadioSessionDelegate* del = [STRadioSessionDelegate new];
        del.maxBytes = maxBodyBytes;
        del.maxRedirects = maxRedirects;

        NSURLSessionConfiguration* cfg = makeSessionConfig(timeoutSec, timeoutSec);
        NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        req.HTTPMethod = @"GET";
        if (!userAgent.empty()) {
            [req setValue:[NSString stringWithUTF8String:userAgent.c_str()] forHTTPHeaderField:@"User-Agent"];
        }
        [req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        [task resume];

        while (dispatch_semaphore_wait(del.doneSem, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0) {
            if ((isCancelled && isCancelled()) || std::chrono::steady_clock::now() >= deadline) {
                [task cancel];
                dispatch_semaphore_wait(del.doneSem, dispatch_time(DISPATCH_TIME_NOW, 1000 * NSEC_PER_MSEC));
                break;
            }
        }
        [session finishTasksAndInvalidate];

        if (isCancelled && isCancelled()) {
            out.status = RadioHttpResult::Status::Canceled;
            return out;
        }
        if (del.tooLarge) {
            out.status = RadioHttpResult::Status::Error;
            out.message = "radio-browser.info: response too large";
            return out;
        }
        if (del.badRedirectScheme) {
            out.status = RadioHttpResult::Status::Error;
            out.message = "invalid redirect";
            return out;
        }
        const int code = del.httpResponse ? static_cast<int>(del.httpResponse.statusCode) : 0;
        out.httpStatus = code;
        if (code == 0) {
            out.status = RadioHttpResult::Status::Unreachable;
            if (std::chrono::steady_clock::now() >= deadline || del.finalError.code == NSURLErrorTimedOut) {
                out.message = "timed out (connect)";
            } else {
                const char* desc = del.finalError.localizedDescription.UTF8String ?: "connection failed";
                out.message = std::string("connect failed (") + desc + ")";
            }
            return out;
        }
        if (code >= 500 || code == 429) {
            out.status = RadioHttpResult::Status::Unreachable;
            out.message = "HTTP " + std::to_string(code);
            return out;
        }
        if (code < 200 || code >= 300) {
            out.status = RadioHttpResult::Status::Error;
            out.message = "radio-browser.info: HTTP " + std::to_string(code);
            return out;
        }
        if (del.finalError) {
            out.status = RadioHttpResult::Status::Unreachable;
            if (std::chrono::steady_clock::now() >= deadline || del.finalError.code == NSURLErrorTimedOut) {
                out.message = "timed out (body)";
            } else {
                const char* desc = del.finalError.localizedDescription.UTF8String ?: "read failed";
                out.message = std::string("read failed (") + desc + ")";
            }
            return out;
        }
        out.status = RadioHttpResult::Status::Ok;
        out.body.assign(reinterpret_cast<const char*>(del.buffer.bytes), del.buffer.length);
        return out;
    }
}

struct PodcastStream::Impl {
    std::mutex mutex;
    std::condition_variable cv;
    NSURLSession* session = nil;
    NSURLSessionDataTask* task = nil;
    std::string buffer;
    size_t offset = 0;
    bool headersDone = false;
    bool done = false;
    bool timedOut = false;
    int status = 0;
    std::string finalUrl;
    std::string contentType;
    int64_t contentLength = -1;
    int64_t rangeTotal = -1;
    std::string redirectLocation;
    std::string failMessage;

    void cancelTransfer() {
        NSURLSession* s = nil;
        NSURLSessionDataTask* t = nil;
        {
            std::lock_guard lock(mutex);
            t = task;
            s = session;
            task = nil;
            session = nil;
            done = true;
            cv.notify_all();
        }
        if (t) [t cancel];
        if (s) [s finishTasksAndInvalidate];
    }
};

PodcastStream::PodcastStream() : impl_(std::make_unique<Impl>()) {}

PodcastStream::~PodcastStream() {
    if (impl_) impl_->cancelTransfer();
}

PodcastStream::OpenInfo PodcastStream::open(const std::string& userAgent,
                                            const std::string& firstUrl,
                                            const std::wstring& headers,
                                            int maxRedirects,
                                            const std::function<bool(const std::string&)>& allowUrl) {
    OpenInfo info;
    std::string url = firstUrl;
    for (int hop = 0;; ++hop) {
        if (allowUrl && !allowUrl(url)) {
            info.error = (hop == 0) ? "an address on the local network" : "redirected to the local network";
            return info;
        }
        const std::string low = lowerAscii(url.substr(0, 8));
        if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0) {
            info.error = "invalid URL";
            return info;
        }
        impl_->cancelTransfer();
        {
            std::lock_guard lock(impl_->mutex);
            impl_->buffer.clear();
            impl_->offset = 0;
            impl_->headersDone = false;
            impl_->done = false;
            impl_->timedOut = false;
            impl_->status = 0;
            impl_->finalUrl.clear();
            impl_->contentType.clear();
            impl_->contentLength = -1;
            impl_->rangeTotal = -1;
            impl_->redirectLocation.clear();
            impl_->failMessage.clear();
        }

        @autoreleasepool {
            NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()] ?: @""];
            if (!nsUrl) {
                info.error = "invalid URL";
                return info;
            }
            STPodcastSessionDelegate* del = [STPodcastSessionDelegate new];
            del.maxRedirects = maxRedirects;
            del.useAllowFilter = (allowUrl != nullptr);

            Impl* p = impl_.get();
            del.onHeaders = ^(NSHTTPURLResponse* resp, NSString* redirectLoc) {
                std::lock_guard lock(p->mutex);
                p->status = static_cast<int>(resp.statusCode);
                if (resp.URL && resp.URL.absoluteString.UTF8String) p->finalUrl = resp.URL.absoluteString.UTF8String;
                if (redirectLoc && redirectLoc.UTF8String) p->redirectLocation = redirectLoc.UTF8String;
                for (id keyObj in resp.allHeaderFields) {
                    if (![keyObj isKindOfClass:[NSString class]]) continue;
                    const std::string name = lowerAscii([(NSString*)keyObj UTF8String] ?: "");
                    id valObj = resp.allHeaderFields[keyObj];
                    const std::string val = ([valObj respondsToSelector:@selector(UTF8String)] && [valObj UTF8String])
                                                ? trimmed([valObj UTF8String])
                                                : "";
                    if (name == "content-type") {
                        std::string ct = lowerAscii(val);
                        if (const size_t semi = ct.find(';'); semi != std::string::npos) ct.resize(semi);
                        p->contentType = trimmed(ct);
                    } else if (name == "content-length") {
                        p->contentLength = val.empty() ? -1 : std::strtoll(val.c_str(), nullptr, 10);
                    } else if (name == "content-range") {
                        const size_t slash = val.rfind('/');
                        if (slash != std::string::npos && slash + 1 < val.size() && val[slash + 1] != '*') {
                            p->rangeTotal = std::strtoll(val.c_str() + slash + 1, nullptr, 10);
                        }
                    }
                }
                p->headersDone = true;
                p->cv.notify_all();
            };
            del.onData = ^(NSData* data) {
                std::lock_guard lock(p->mutex);
                if (p->offset >= p->buffer.size()) {
                    p->buffer.clear();
                    p->offset = 0;
                }
                p->buffer.append(reinterpret_cast<const char*>(data.bytes), data.length);
                p->cv.notify_all();
            };
            del.onComplete = ^(NSError* error) {
                std::lock_guard lock(p->mutex);
                if (error && !p->headersDone && !p->redirectLocation.empty() && allowUrl != nullptr) {
                    // Expected cancel from willPerformHTTPRedirection for manual hop-by-hop handling.
                } else if (error) {
                    if (error.code == NSURLErrorTimedOut) {
                        p->timedOut = true;
                        p->failMessage = "receive failed (timed out)";
                    } else {
                        const char* desc = error.localizedDescription.UTF8String ?: "transfer failed";
                        p->failMessage = std::string("receive failed (") + desc + ")";
                    }
                }
                p->done = true;
                p->cv.notify_all();
            };

            NSURLSessionConfiguration* cfg = makeSessionConfig(20.0, 3600.0);
            NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
            NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
            req.HTTPMethod = @"GET";
            req.timeoutInterval = 10.0; // Connect / response start within 10s
            if (!userAgent.empty()) {
                [req setValue:[NSString stringWithUTF8String:userAgent.c_str()] forHTTPHeaderField:@"User-Agent"];
            }
            for (size_t at = 0; at < headers.size();) {
                size_t end = headers.find(L"\r\n", at);
                if (end == std::wstring::npos) end = headers.size();
                if (end > at) {
                    const std::string line = toUtf8(headers.substr(at, end - at));
                    const size_t colon = line.find(':');
                    if (colon != std::string::npos) {
                        NSString* k = [NSString stringWithUTF8String:trimmed(std::string_view(line).substr(0, colon)).c_str()];
                        NSString* v = [NSString stringWithUTF8String:trimmed(std::string_view(line).substr(colon + 1)).c_str()];
                        if (k && v) [req setValue:v forHTTPHeaderField:k];
                    }
                }
                at = end + 2;
            }
            NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
            {
                std::lock_guard lock(impl_->mutex);
                impl_->session = session;
                impl_->task = task;
            }
            [task resume];
        }

        {
            std::unique_lock lock(impl_->mutex);
            const bool arrived = impl_->cv.wait_for(lock, std::chrono::seconds(15), [&] {
                return impl_->headersDone || impl_->done;
            });
            if (!arrived) {
                lock.unlock();
                impl_->cancelTransfer();
                info.error = "receive failed (timed out)";
                return info;
            }
            if (!impl_->headersDone || impl_->status == 0) {
                info.error = impl_->failMessage.empty() ? "receive failed" : impl_->failMessage;
                return info;
            }
            if (allowUrl && isRedirectCode(impl_->status) && !impl_->redirectLocation.empty()) {
                std::string next;
                @autoreleasepool {
                    NSURL* baseUrl = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()] ?: @""];
                    NSURL* relUrl =
                        [NSURL URLWithString:[NSString stringWithUTF8String:impl_->redirectLocation.c_str()] ?: @""
                               relativeToURL:baseUrl]
                            .absoluteURL;
                    if (relUrl && relUrl.absoluteString.UTF8String) next = relUrl.absoluteString.UTF8String;
                }
                if (!next.empty()) {
                    if (hop >= maxRedirects) {
                        info.error = "too many redirects";
                        return info;
                    }
                    url = next;
                    continue;
                }
            }
            info.ok = true;
            info.status = impl_->status;
            info.finalUrl = impl_->finalUrl.empty() ? url : impl_->finalUrl;
            info.contentType = impl_->contentType;
            info.contentLength = impl_->contentLength;
            info.rangeTotal = impl_->rangeTotal;
            return info;
        }
    }
}

int PodcastStream::readSome(char* buf, size_t n, std::string& errorMsg) {
    std::unique_lock lock(impl_->mutex);
    if (impl_->offset >= impl_->buffer.size() && !impl_->done) {
        const bool ok = impl_->cv.wait_for(lock, std::chrono::seconds(20), [&] {
            return impl_->done || impl_->offset < impl_->buffer.size();
        });
        if (!ok) {
            lock.unlock();
            impl_->cancelTransfer();
            errorMsg = "read failed (timed out)";
            return -1;
        }
    }
    if (impl_->offset >= impl_->buffer.size()) {
        if (!impl_->failMessage.empty()) {
            errorMsg = impl_->failMessage;
            return -1;
        }
        return 0;
    }
    const size_t got = std::min(n, impl_->buffer.size() - impl_->offset);
    std::memcpy(buf, impl_->buffer.data() + impl_->offset, got);
    impl_->offset += got;
    return static_cast<int>(got);
}

bool probeAudioFile(const std::string& filePath, bool withPicture, AudioProbe& out) {
    if (filePath.empty()) return false;
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:filePath.c_str()] ?: @""];
        if (!url) return false;
        AudioFileID afid = nullptr;
        if (AudioFileOpenURL((__bridge CFURLRef)url, kAudioFileReadPermission, 0, &afid) != noErr || !afid) {
            return false;
        }
        Float64 estDur = 0.0;
        UInt32 propSize = sizeof(estDur);
        if (AudioFileGetProperty(afid, kAudioFilePropertyEstimatedDuration, &propSize, &estDur) == noErr && estDur > 0.0) {
            out.durationMs = static_cast<int>(std::clamp<double>(estDur * 1000.0, 0.0, static_cast<double>(INT32_MAX)));
        }

        CFDictionaryRef infoDict = nullptr;
        UInt32 dictSize = sizeof(infoDict);
        if (AudioFileGetProperty(afid, kAudioFilePropertyInfoDictionary, &dictSize, &infoDict) == noErr && infoDict) {
            NSDictionary* dict = (__bridge_transfer NSDictionary*)infoDict;
            auto getTag = [&](NSString* key) -> std::string {
                id v = dict[key];
                if ([v isKindOfClass:[NSString class]]) {
                    const char* utf = [(NSString*)v UTF8String];
                    return utf ? trimmed(utf) : std::string();
                }
                if ([v isKindOfClass:[NSNumber class]]) {
                    const char* utf = [[(NSNumber*)v stringValue] UTF8String];
                    return utf ? trimmed(utf) : std::string();
                }
                return {};
            };
            out.title = getTag(@kAFInfoDictionary_Title);
            out.artist = getTag(@kAFInfoDictionary_Artist);
            out.album = getTag(@kAFInfoDictionary_Album);
            out.genre = getTag(@kAFInfoDictionary_Genre);
            out.track = getTag(@kAFInfoDictionary_TrackNumber);
            out.date = getTag(@kAFInfoDictionary_Year);
            if (out.date.empty()) out.date = getTag(@kAFInfoDictionary_RecordedDate);
        }

        if (withPicture) {
            CFDataRef artData = nullptr;
            UInt32 artSize = sizeof(artData);
            if (AudioFileGetProperty(afid, kAudioFilePropertyAlbumArtwork, &artSize, &artData) == noErr && artData) {
                NSData* nsData = (__bridge_transfer NSData*)artData;
                if (nsData.length > 0) {
                    out.picture.assign(reinterpret_cast<const char*>(nsData.bytes), nsData.length);
                }
            }
        }
        AudioFileClose(afid);
        return true;
    }
}

} // namespace st::app::mac
