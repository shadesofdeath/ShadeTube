// macOS sign-in window: NSWindow + WKWebView + non-persistent WKWebsiteDataStore + WKHTTPCookieStoreObserver.
#include "app/LoginWindow.h"

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#import <AppKit/AppKit.h>
#import <Network/Network.h>
#import <WebKit/WebKit.h>

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

@interface STLoginWindowController : NSObject <WKNavigationDelegate, WKHTTPCookieStoreObserver, NSWindowDelegate>
- (instancetype)initWithSpec:(st::app::LoginSpec)spec
                      parent:(NSWindow*)parent
                      onDone:(std::function<void(std::string)>)onDone;
- (void)open;
@end

@implementation STLoginWindowController {
    st::app::LoginSpec _spec;
    std::function<void(std::string)> _onDone;
    NSWindow* _window;
    WKWebView* _webView;
    WKWebsiteDataStore* _dataStore;
    NSURL* _cookieUrl;
    BOOL _finished;
    id _selfRetain;
}

- (instancetype)initWithSpec:(st::app::LoginSpec)spec
                      parent:(NSWindow*)parent
                      onDone:(std::function<void(std::string)>)onDone {
    self = [super init];
    if (!self) return nil;

    _spec = std::move(spec);
    _onDone = std::move(onDone);
    _finished = NO;

    std::string startUrl = _spec.startUrl;
    if (!_spec.startUrlEnv.empty()) {
        if (const char* v = std::getenv(_spec.startUrlEnv.c_str()); v && *v) startUrl = v;
    }
    std::string cookieUrl = _spec.cookieUrl;
    if (!_spec.cookieUrlEnv.empty()) {
        if (const char* v = std::getenv(_spec.cookieUrlEnv.c_str()); v && *v) cookieUrl = v;
    }
    _cookieUrl = [NSURL URLWithString:[NSString stringWithUTF8String:cookieUrl.c_str()] ?: @""];

    WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
    _dataStore = [WKWebsiteDataStore nonPersistentDataStore];
    if (@available(macOS 14.0, *)) {
        const auto p = st::proxy::current();
        if (p.named() && p.usable()) {
            nw_endpoint_t ep = nw_endpoint_create_host(p.host.c_str(), std::to_string(p.port).c_str());
            if (ep) {
                nw_proxy_config_t proxyCfg = (p.mode == st::proxy::Mode::Http)
                                                 ? nw_proxy_config_create_http_connect(ep, nullptr)
                                                 : nw_proxy_config_create_socksv5(ep);
                if (proxyCfg) {
                    if (!p.user.empty()) {
                        nw_proxy_config_set_username_and_password(proxyCfg, p.user.c_str(), p.password.c_str());
                    }
                    _dataStore.proxyConfigurations = @[ proxyCfg ];
                }
            }
        }
    }
    config.websiteDataStore = _dataStore;

    NSRect frame = NSMakeRect(0, 0, 520, 680);
    _window = [[NSWindow alloc] initWithContentRect:frame
                                          styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                     NSWindowStyleMaskResizable)
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    const std::string titleUtf8 = st::toUtf8(_spec.title);
    _window.title = titleUtf8.empty() ? @"Sign in" : ([NSString stringWithUTF8String:titleUtf8.c_str()] ?: @"Sign in");
    _window.delegate = self;
    _window.releasedWhenClosed = NO;

    _webView = [[WKWebView alloc] initWithFrame:frame configuration:config];
    _webView.navigationDelegate = self;
    _webView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _window.contentView = _webView;

    if (parent) {
        const NSRect pFrame = parent.frame;
        NSPoint origin = NSMakePoint(NSMidX(pFrame) - frame.size.width * 0.5, NSMidY(pFrame) - frame.size.height * 0.5);
        [_window setFrameOrigin:origin];
    } else {
        [_window center];
    }

    [_dataStore.httpCookieStore addObserver:self];

    NSURL* start = [NSURL URLWithString:[NSString stringWithUTF8String:startUrl.c_str()] ?: @""];
    if (start) [_webView loadRequest:[NSURLRequest requestWithURL:start]];
    return self;
}

- (void)open {
    _selfRetain = self;
    [_window makeKeyAndOrderFront:nil];
}

- (void)finishWithValue:(std::string)value {
    if (_finished) return;
    _finished = YES;
    [_dataStore.httpCookieStore removeObserver:self];
    _webView.navigationDelegate = nil;
    _window.delegate = nil;
    [_window close];
    auto cb = std::move(_onDone);
    if (cb) {
        st::Dispatcher::post([cb = std::move(cb), value = std::move(value)]() mutable { cb(std::move(value)); });
    }
    _selfRetain = nil;
}

- (void)checkCookies {
    if (_finished || !_cookieUrl) return;
    [_dataStore.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie*>* cookies) {
        if (_finished) return;
        NSString* targetHost = _cookieUrl.host.lowercaseString ?: @"";
        NSString* targetPath = _cookieUrl.path.length > 0 ? _cookieUrl.path : @"/";
        const BOOL isHttps = [_cookieUrl.scheme.lowercaseString isEqualToString:@"https"];

        std::vector<std::pair<std::string, std::string>> jar;
        for (NSHTTPCookie* c in cookies) {
            if (c.isSecure && !isHttps) continue;
            NSString* domain = c.domain.lowercaseString ?: @"";
            const BOOL domainMatch = [domain hasPrefix:@"."]
                                         ? ([targetHost isEqualToString:[domain substringFromIndex:1]] ||
                                            [targetHost hasSuffix:domain])
                                         : [targetHost isEqualToString:domain];
            if (!domainMatch) continue;
            if (c.path.length > 0 && ![targetPath hasPrefix:c.path]) continue;
            jar.emplace_back(c.name.UTF8String ?: "", c.value.UTF8String ?: "");
        }
        std::string result = st::app::loginCookies(_spec, jar);
        if (!result.empty()) {
            ST_LOG_INFO(_spec.logTag, "login: session cookies acquired");
            [self finishWithValue:std::move(result)];
        }
    }];
}

- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation {
    [self checkCookies];
}

- (void)cookiesDidChangeInCookieStore:(WKHTTPCookieStore*)cookieStore {
    [self checkCookies];
}

- (void)windowWillClose:(NSNotification*)notification {
    [self finishWithValue:{}];
}

@end

namespace st::app {

void LoginWindow::open(void* parentWindow, std::wstring /*userDataDir*/, LoginSpec spec,
                       std::function<void(std::string)> onDone) {
    @autoreleasepool {
        NSWindow* parent = parentWindow ? (__bridge NSWindow*)parentWindow : NSApp.keyWindow;
        STLoginWindowController* ctrl = [[STLoginWindowController alloc] initWithSpec:std::move(spec)
                                                                               parent:parent
                                                                               onDone:std::move(onDone)];
        [ctrl open];
    }
}

} // namespace st::app
