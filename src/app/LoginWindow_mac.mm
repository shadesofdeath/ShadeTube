// LoginWindow on macOS: no sign-in window yet (WebKitGTK does not exist on macOS). open() logs and hands back "" on the
// next turn; the caller offers its other way in.
#include "app/LoginWindow.h"

#include "core/Dispatcher.h"
#include "core/Log.h"

#include <string>
#include <utility>

namespace st::app {

// Any sign-in (a LoginSpec: the YouTube Music history's Google sign-in): not on macOS yet. The caller offers its
// other way in (the YouTube Music history: a session pasted from the browser).
// TODO(macOS): an NSWindow with a WKWebView (GTK 4's macOS backend runs the NSApplication event loop, so an AppKit
// window lives next to the GTK windows), a non-persistent WKWebsiteDataStore per sign-in, spec.startUrl, and after
// every finished load and cookie change the WKHTTPCookieStore's cookies for spec.cookieUrl -> loginCookies() in
// LoginWindow.h; the app-wide proxy (core/Proxy) -> WKWebsiteDataStore.proxyConfigurations (macOS 14+).
void LoginWindow::open(void* /*parentWindow*/, std::wstring /*userDataDir*/, LoginSpec spec, std::function<void(std::string)> onDone) {
    ST_LOG_INFO(spec.logTag, "login: this sign-in window is not on macOS yet");
    if (onDone) st::Dispatcher::post([onDone = std::move(onDone)]() mutable { onDone(std::string{}); });
}

} // namespace st::app
