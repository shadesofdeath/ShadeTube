// LoginWindow on Linux: the same Spotube-style flow as the WebView2 window (LoginWindow.cpp), in a GTK window with a
// WebKitGTK 6.0 web view. accounts.spotify.com opens in a network session of its own, kept in the login's folder
// (Session::beginLogin: one per login, so a second account starts with an empty cookie jar); after every finished load
// and every cookie change the cookie manager is asked for open.spotify.com's cookies, and the sp_dc cookie closes the
// window. Pop-ups ("Continue with Google / Apple / Facebook") load in the same view.
//
// The app-wide proxy (core/Proxy) is given to the session when it is made: Sistem = the desktop's own proxy setting
// (GProxyResolver / GSettings), Kapalı = no proxy, HTTP / SOCKS5 = that server with its user name / password in the URI
// (GLib's proxies answer Basic / the SOCKS5 user-password auth themselves), with "Yerel adresleri atla" as WebKit's
// ignore list.
//
// Dev: SHADETUBE_LOGIN_URL (the start page) and SHADETUBE_LOGIN_COOKIE_URL (whose cookies are read) replace the Spotify
// URLs, so a local test page can set a fake sp_dc (tests never sign in anywhere); a LoginSpec names its own variables
// (the Google sign-in: SHADETUBE_YTM_LOGIN_URL / SHADETUBE_YTM_LOGIN_COOKIE_URL).
#include "app/LoginWindow.h"

#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#include <gtk/gtk.h>
#include <libsoup/soup.h>
#include <webkit/webkit.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace st::app {
namespace {

constexpr const char* kStartUrl = "https://accounts.spotify.com/en/login?continue=https%3A%2F%2Fopen.spotify.com%2F";
constexpr const char* kCookieUrl = "https://open.spotify.com";

LoginSpec spotifySpec() {
    LoginSpec s;
    s.title = tr(L"Spotify ile bağlan");
    s.startUrl = kStartUrl;
    s.cookieUrl = kCookieUrl;
    s.required = {"sp_dc"};
    s.logTag = "spotify";
    s.startUrlEnv = "SHADETUBE_LOGIN_URL";
    s.cookieUrlEnv = "SHADETUBE_LOGIN_COOKIE_URL";
    return s;
}

std::string envOr(const std::string& name, const std::string& fallback) {
    const char* v = name.empty() ? nullptr : std::getenv(name.c_str());
    return v && *v ? std::string(v) : fallback;
}

// user:password@ for a proxy URI, percent-encoded.
std::string userInfo(const proxy::Config& c) {
    if (c.user.empty()) return {};
    gchar* u = g_uri_escape_string(c.user.c_str(), nullptr, FALSE);
    gchar* p = g_uri_escape_string(c.password.c_str(), nullptr, FALSE);
    std::string out = std::string(u ? u : "") + (c.password.empty() ? "" : ":" + std::string(p ? p : "")) + "@";
    g_free(u);
    g_free(p);
    return out;
}

void applyProxy(WebKitNetworkSession* session) {
    const proxy::Config c = proxy::current();
    switch (c.mode) {
    case proxy::Mode::System: return;   // WEBKIT_NETWORK_PROXY_MODE_DEFAULT: the desktop's setting
    case proxy::Mode::Off: webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_NO_PROXY, nullptr); return;
    case proxy::Mode::Http:
    case proxy::Mode::Socks5: break;
    }
    if (!c.usable()) {
        // Never direct: a proxy that can't be used fails the page instead (an unreachable proxy address).
        WebKitNetworkProxySettings* s = webkit_network_proxy_settings_new("http://127.0.0.1:9", nullptr);
        webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, s);
        webkit_network_proxy_settings_free(s);
        return;
    }
    const std::string host = c.host.find(':') != std::string::npos ? "[" + c.host + "]" : c.host;
    const std::string uri = std::string(c.mode == proxy::Mode::Socks5 ? "socks5://" : "http://") + userInfo(c) + host + ":" +
                            std::to_string(c.port);
    static const char* const kLocal[] = {"localhost", "127.0.0.0/8", "::1", "10.0.0.0/8", "172.16.0.0/12",
                                         "192.168.0.0/16", "169.254.0.0/16", "fe80::/10", "*.local", nullptr};
    WebKitNetworkProxySettings* s = webkit_network_proxy_settings_new(uri.c_str(), c.bypassLocal ? kLocal : nullptr);
    webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, s);
    webkit_network_proxy_settings_free(s);
}

// One live login session. Self-owning: frees itself (deferred) once finished.
class Impl {
public:
    static void open(GtkWindow* parent, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone) {
        auto* self = new Impl(parent, std::move(userDataDir), std::move(spec), std::move(onDone));
        if (!self->create()) self->finish({});
    }

private:
    Impl(GtkWindow* parent, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone)
        : parent_(parent), dir_(std::filesystem::path(userDataDir)), spec_(std::move(spec)), onDone_(std::move(onDone)),
          startUrl_(envOr(spec_.startUrlEnv, spec_.startUrl)), cookieUrl_(envOr(spec_.cookieUrlEnv, spec_.cookieUrl)) {
        if (parent_) g_object_add_weak_pointer(G_OBJECT(parent_), reinterpret_cast<gpointer*>(&parent_));
    }

    ~Impl() {
        if (parent_) g_object_remove_weak_pointer(G_OBJECT(parent_), reinterpret_cast<gpointer*>(&parent_));
    }

    bool create() {
        if (startUrl_ != spec_.startUrl) ST_LOG_INFO(spec_.logTag, "login window: dev start page {}", startUrl_);
        std::error_code ec;
        std::filesystem::create_directories(dir_ / "data", ec);
        std::filesystem::create_directories(dir_ / "cache", ec);
        session_ = webkit_network_session_new((dir_ / "data").c_str(), (dir_ / "cache").c_str());
        if (!session_) {
            ST_LOG_ERROR(spec_.logTag, "WebKitGTK network session failed");
            return false;
        }
        applyProxy(session_);
        cookies_ = webkit_network_session_get_cookie_manager(session_);
        changedHandler_ = g_signal_connect(cookies_, "changed", G_CALLBACK(+[](WebKitCookieManager*, gpointer p) {
                                               static_cast<Impl*>(p)->pollCookie();
                                           }),
                                           this);

        view_ = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session", session_, nullptr));
        g_object_ref_sink(view_);
        g_signal_connect(view_, "load-changed", G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent ev, gpointer p) {
                             if (ev == WEBKIT_LOAD_FINISHED) static_cast<Impl*>(p)->pollCookie();
                         }),
                         this);
        // A pop-up sign-in (Google / Apple / Facebook) loads in this same view instead of a window we never open.
        g_signal_connect(view_, "create", G_CALLBACK(+[](WebKitWebView* v, WebKitNavigationAction* a, gpointer) -> GtkWidget* {
                             if (WebKitURIRequest* req = webkit_navigation_action_get_request(a)) webkit_web_view_load_request(v, req);
                             return nullptr;
                         }),
                         nullptr);

        window_ = GTK_WINDOW(gtk_window_new());
        g_object_ref(window_);   // ours until teardown (gtk_window_destroy drops GTK's own reference)
        const std::string title = toUtf8(spec_.title);
        gtk_window_set_title(window_, title.c_str());
        gtk_window_set_default_size(window_, 520, 760);
        if (parent_) {
            gtk_window_set_transient_for(window_, parent_);
            gtk_window_set_modal(window_, TRUE);
            gtk_window_set_destroy_with_parent(window_, TRUE);
        }
        gtk_window_set_child(window_, GTK_WIDGET(view_));
        g_signal_connect(window_, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer p) -> gboolean {
                             static_cast<Impl*>(p)->finish({});
                             return TRUE;   // teardown destroys it
                         }),
                         this);
        gtk_window_present(window_);
        webkit_web_view_load_uri(view_, startUrl_.c_str());
        return true;
    }

    void pollCookie() {
        if (finished_ || !cookies_) return;
        webkit_cookie_manager_get_cookies(
            cookies_, cookieUrl_.c_str(), nullptr,
            [](GObject* src, GAsyncResult* res, gpointer p) {
                auto* self = static_cast<Impl*>(p);
                GError* err = nullptr;
                GList* list = webkit_cookie_manager_get_cookies_finish(WEBKIT_COOKIE_MANAGER(src), res, &err);
                if (err) g_error_free(err);
                std::vector<std::pair<std::string, std::string>> jar;
                for (GList* it = list; it; it = it->next) {
                    auto* c = static_cast<SoupCookie*>(it->data);
                    const char* n = soup_cookie_get_name(c);
                    const char* v = soup_cookie_get_value(c);
                    if (n && *n) jar.emplace_back(n, v ? v : "");
                }
                g_list_free_full(list, reinterpret_cast<GDestroyNotify>(soup_cookie_free));
                std::string value = self->finished_ ? std::string{} : loginCookies(self->spec_, jar);
                --self->pending_;
                // Several queries can be in flight (load-changed + cookie "changed"): once finished, whichever answers
                // last must still tear down, even if it found sp_dc too (finish() returns early when already finished).
                if (!value.empty() && !self->finished_) self->finish(std::move(value));
                else if (self->finished_ && self->pending_ == 0) self->teardownLater();
            },
            this);
        ++pending_;
    }

    void finish(std::string cookie) {
        if (finished_) return;
        finished_ = true;
        cookie_ = std::move(cookie);
        if (!cookie_.empty())   // never the value itself
            ST_LOG_INFO(spec_.logTag, "login: {} captured", spec_.wholeJar ? std::string("the session cookies") : spec_.required.front());
        teardownLater();
    }

    // Outside the WebKit / GTK signal we are likely inside; once no cookie query of ours is still running (its
    // callback holds `this`).
    void teardownLater() {
        if (pending_ > 0 || teardownQueued_) return;
        teardownQueued_ = true;
        Dispatcher::post([this] { teardown(); });
    }

    void teardown() {
        if (cookies_ && changedHandler_) g_signal_handler_disconnect(cookies_, changedHandler_);
        changedHandler_ = 0;
        if (view_) {
            webkit_web_view_stop_loading(view_);
            g_signal_handlers_disconnect_by_data(view_, this);
        }
        if (window_) {
            g_signal_handlers_disconnect_by_data(window_, this);
            gtk_window_destroy(window_);
            g_object_unref(window_);
            window_ = nullptr;
        }
        if (view_) g_object_unref(view_);
        view_ = nullptr;
        cookies_ = nullptr;
        if (session_) g_object_unref(session_);
        session_ = nullptr;
        if (parent_) gtk_window_present(parent_);
        auto cb = std::move(onDone_);
        std::string cookie = std::move(cookie_);
        delete this;
        if (cb) cb(std::move(cookie));
    }

    GtkWindow* parent_ = nullptr;   // weak
    std::filesystem::path dir_;
    LoginSpec spec_;
    std::function<void(std::string)> onDone_;
    std::string startUrl_, cookieUrl_;
    WebKitNetworkSession* session_ = nullptr;
    WebKitCookieManager* cookies_ = nullptr;   // owned by the session
    gulong changedHandler_ = 0;
    WebKitWebView* view_ = nullptr;
    GtkWindow* window_ = nullptr;
    std::string cookie_;
    int pending_ = 0;               // cookie queries in flight
    bool finished_ = false;
    bool teardownQueued_ = false;
};

} // namespace

void LoginWindow::open(void* parentWindow, std::wstring userDataDir, std::function<void(std::string)> onDone) {
    // `parentWindow` is the app window's GtkWindow (or null).
    GtkWindow* parent = parentWindow && GTK_IS_WINDOW(parentWindow) ? GTK_WINDOW(parentWindow) : nullptr;
    Impl::open(parent, std::move(userDataDir), spotifySpec(), std::move(onDone));
}

void LoginWindow::open(void* parentWindow, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone) {
    GtkWindow* parent = parentWindow && GTK_IS_WINDOW(parentWindow) ? GTK_WINDOW(parentWindow) : nullptr;
    Impl::open(parent, std::move(userDataDir), std::move(spec), std::move(onDone));
}

} // namespace st::app
