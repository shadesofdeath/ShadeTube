// LoginWindow on macOS: the same flow as LoginWindow_linux.cpp, in an NSWindow with a WKWebView (WebKitGTK does not
// exist on macOS). accounts.spotify.com opens in a non-persistent website data store (one per login, so a second
// account starts with an empty cookie jar); after every finished load and every cookie change the cookie store is
// asked for open.spotify.com's cookies, and the sp_dc cookie closes the window. Closing the window without signing in
// reports an empty cookie.
//
// GTK 4's macOS backend runs the NSApplication event loop, so an AppKit window lives next to the GTK windows.
//
// Dev: SHADETUBE_LOGIN_URL / SHADETUBE_LOGIN_COOKIE_URL replace the Spotify URLs, as on Linux.
// TODO: the app-wide proxy (core/Proxy) -> WKWebsiteDataStore.proxyConfigurations (macOS 14+).
#include "app/LoginWindow.h"

#include "core/Dispatcher.h"
#include "core/Log.h"

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

#include <cstdlib>
#include <string>

namespace {
constexpr const char* kTag = "spotify";
constexpr const char* kStartUrl = "https://accounts.spotify.com/en/login?continue=https%3A%2F%2Fopen.spotify.com%2F";
constexpr const char* kCookieUrl = "https://open.spotify.com";

std::string envOr(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::string(v) : std::string(fallback);
}
} // namespace

@interface STLoginController : NSObject <WKNavigationDelegate, WKUIDelegate, WKHTTPCookieStoreObserver, NSWindowDelegate>
- (instancetype)initWithDone:(std::function<void(std::string)>)onDone;
- (void)show;
@end

@implementation STLoginController {
    std::function<void(std::string)> _onDone;
    NSWindow* _window;
    WKWebView* _view;
    WKHTTPCookieStore* _cookies;
    NSString* _cookieHost;
    std::string _cookie;
    BOOL _finished;
    STLoginController* _selfRef;   // keeps the controller alive while the window is open
}

- (instancetype)initWithDone:(std::function<void(std::string)>)onDone {
    if ((self = [super init])) {
        _onDone = std::move(onDone);
        NSURL* cookieUrl = [NSURL URLWithString:[NSString stringWithUTF8String:envOr("SHADETUBE_LOGIN_COOKIE_URL", kCookieUrl).c_str()]];
        _cookieHost = cookieUrl.host ?: @"open.spotify.com";
    }
    return self;
}

- (void)show {
    _selfRef = self;
    WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
    config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
    _cookies = config.websiteDataStore.httpCookieStore;
    [_cookies addObserver:self];

    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 480, 720)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.title = @"Spotify";
    _window.releasedWhenClosed = NO;
    _window.delegate = self;

    _view = [[WKWebView alloc] initWithFrame:_window.contentView.bounds configuration:config];
    _view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _view.navigationDelegate = self;
    _view.UIDelegate = self;
    [_window.contentView addSubview:_view];

    NSString* start = [NSString stringWithUTF8String:envOr("SHADETUBE_LOGIN_URL", kStartUrl).c_str()];
    [_view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:start]]];
    [_window center];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)checkCookies {
    if (_finished) return;
    [_cookies getAllCookies:^(NSArray<NSHTTPCookie*>* all) {
        if (self->_finished) return;
        for (NSHTTPCookie* c in all) {
            if (![c.name isEqualToString:@"sp_dc"] || c.value.length == 0) continue;
            NSString* domain = [c.domain hasPrefix:@"."] ? [c.domain substringFromIndex:1] : c.domain;
            if (![self->_cookieHost isEqualToString:domain] && ![self->_cookieHost hasSuffix:[@"." stringByAppendingString:domain]])
                continue;
            self->_cookie = c.value.UTF8String;
            ST_LOG_INFO(kTag, "login: sp_dc captured");
            [self finish];
            return;
        }
    }];
}

- (void)finish {
    if (_finished) return;
    _finished = YES;
    // Leave the WebKit callback first, like the Linux window's teardownLater().
    dispatch_async(dispatch_get_main_queue(), ^{
        [self->_cookies removeObserver:self];
        self->_view.navigationDelegate = nil;
        self->_view.UIDelegate = nil;
        [self->_view stopLoading];
        self->_window.delegate = nil;
        [self->_window close];
        auto cb = std::move(self->_onDone);
        std::string cookie = std::move(self->_cookie);
        self->_selfRef = nil;
        if (cb) st::Dispatcher::post([cb = std::move(cb), cookie = std::move(cookie)]() mutable { cb(std::move(cookie)); });
    });
}

// WKNavigationDelegate
- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation { [self checkCookies]; }

// WKUIDelegate: pop-ups ("Continue with Google / Apple / Facebook") load in the same view.
- (WKWebView*)webView:(WKWebView*)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)navigationAction
                    windowFeatures:(WKWindowFeatures*)windowFeatures {
    if (navigationAction.request.URL) [webView loadRequest:navigationAction.request];
    return nil;
}

// WKHTTPCookieStoreObserver
- (void)cookiesDidChangeInCookieStore:(WKHTTPCookieStore*)cookieStore { [self checkCookies]; }

// NSWindowDelegate: closed by the user without signing in.
- (void)windowWillClose:(NSNotification*)notification {
    if (_finished) return;
    ST_LOG_INFO(kTag, "login: window closed without sp_dc");
    [self finish];
}

@end

namespace st::app {

void LoginWindow::open(void* /*parentWindow*/, std::wstring /*userDataDir*/, std::function<void(std::string)> onDone) {
    STLoginController* c = [[STLoginController alloc] initWithDone:std::move(onDone)];
    [c show];
}

// Any other sign-in (a LoginSpec: the YouTube Music history's Google sign-in): not on macOS yet. The caller offers its
// other way in (the YouTube Music history: a session pasted from the browser).
// TODO(macOS): the window above with spec.startUrl / cookieUrl / required / wholeJar (loginCookies() in LoginWindow.h).
void LoginWindow::open(void* /*parentWindow*/, std::wstring /*userDataDir*/, LoginSpec spec, std::function<void(std::string)> onDone) {
    ST_LOG_INFO(spec.logTag, "login: this sign-in window is not on macOS yet");
    if (onDone) st::Dispatcher::post([onDone = std::move(onDone)]() mutable { onDone(std::string{}); });
}

} // namespace st::app
