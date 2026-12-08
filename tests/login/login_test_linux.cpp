// login_test (Linux) - app/LoginWindow_linux.cpp, the WebKitGTK login window, against a fake local page.
//
// Never signs in anywhere: the window is pointed at a server on 127.0.0.1 that serves a test page and, on /set, a fake
// `session` cookie. Checks 1-4 use a value-only spec of that cookie whose start page and cookie URL come from the
// environment variables it names (the dev override); check 5 passes the local URLs in the spec. Checks:
//   1. the window opens the start page (and, with --shot <file.png>, saves a picture of it);
//   2. the cookie set by a later page is captured, onDone gets its value only, the window goes away, the profile is in
//      the sign-in's own folder;
//   3. a cookie of another name is not taken;
//   4. closing the window first (a second window, a fresh profile) calls onDone("");
//   5. a whole-jar spec (the YouTube Music history's): cookies set over two pages; onDone gets every cookie of the site
//      once SAPISID and SID are both there, not before.
// Needs a display (Wayland / X11; WSLg works). Exit codes: 0 ok, 1 no display / setup failed, 3 a check failed.
#include "app/LoginWindow.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/ThreadPool.h"

#include <gtk/gtk.h>
#include <webkit/webkit.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <netinet/in.h>
#include <optional>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;

namespace {

constexpr const char* kFakeCookie = "FAKE-session-for-tests-0123456789";
int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

// One request per connection; /login: the test page, /other: an unrelated cookie, /set: the fake session cookie,
// /yt: PREF and SID then on to /yt2: SAPISID.
struct FakeServer {
    int ls = -1;
    uint16_t port = 0;
    std::thread th;
    std::atomic<int> logins{0}, sets{0}, yt2{0};
    bool start() {
        ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(ls, 8) != 0 ||
            getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len) != 0)
            return false;
        port = ntohs(a.sin_port);
        th = std::thread([this] { loop(); });
        return true;
    }
    void loop() {
        for (;;) {
            const int s = accept(ls, nullptr, nullptr);
            if (s < 0) return;
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = recv(s, buf, sizeof buf, 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            const std::string path = req.substr(req.find(' ') + 1, req.find(' ', req.find(' ') + 1) - req.find(' ') - 1);
            std::string extra, body;
            if (path.rfind("/login", 0) == 0) {
                ++logins;
                body = R"(<!doctype html><html><head><meta charset="utf-8"><title>Fake login</title>
<style>body{font:16px sans-serif;background:#121212;color:#fff;display:flex;flex-direction:column;align-items:center;
justify-content:center;height:90vh;margin:0}.b{background:#1ed760;color:#000;border-radius:24px;padding:12px 32px;
font-weight:bold}</style></head><body><h2>ShadeTube login test</h2><p>A local fake page &mdash; it signs in nowhere.</p>
<p>Türkçe: ğüşiöç ĞÜŞİÖÇ</p><div class="b">Sign in (fake)</div></body></html>)";
            } else if (path == "/other") {
                extra = "Set-Cookie: not_session=other; Path=/\r\n";
                body = "<html><body>other</body></html>";
            } else if (path == "/yt") {
                extra = "Set-Cookie: PREF=f6=40000000; Path=/\r\nSet-Cookie: SID=fake-sid; Path=/; HttpOnly\r\n";
                body = "<html><body>step 1<script>setTimeout(() => location.href = '/yt2', 400)</script></body></html>";
            } else if (path == "/yt2") {
                ++yt2;
                extra = "Set-Cookie: SAPISID=fake-sapisid/A; Path=/\r\n";
                body = "<html><body>step 2</body></html>";
            } else if (path == "/set") {
                ++sets;
                extra = std::string("Set-Cookie: session=") + kFakeCookie + "; Path=/; HttpOnly; Max-Age=3600\r\n";
                body = "<html><body>signed in (fake)</body></html>";
            } else {
                body = "<html><body>404</body></html>";
            }
            const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                                     std::to_string(body.size()) + "\r\n" + extra + "Connection: close\r\n\r\n" + body;
            (void)send(s, resp.data(), resp.size(), MSG_NOSIGNAL);
            close(s);
        }
    }
    std::string url(const char* path) const { return "http://127.0.0.1:" + std::to_string(port) + path; }
    ~FakeServer() {
        if (ls >= 0) shutdown(ls, SHUT_RDWR), close(ls);
        if (th.joinable()) th.join();
    }
};

// A value-only sign-in of the `session` cookie; its start page and cookie URL come from the variables it names (set to
// the fake server's in main()), so the URLs below are only shown if the override fails.
st::app::LoginSpec sessionSpec(const FakeServer& server) {
    st::app::LoginSpec s;
    s.title = L"login_test";
    s.startUrl = server.url("/unused");
    s.cookieUrl = server.url("/");
    s.required = {"session"};
    s.logTag = "login_test";
    s.startUrlEnv = "SHADETUBE_LOGIN_TEST_URL";
    s.cookieUrlEnv = "SHADETUBE_LOGIN_TEST_COOKIE_URL";
    return s;
}

// The login's toplevel (the only GtkWindow the test has).
GtkWindow* loginWindow() {
    GListModel* tops = gtk_window_get_toplevels();
    GtkWindow* found = nullptr;
    for (guint i = 0; i < g_list_model_get_n_items(tops) && !found; ++i) {
        auto* w = static_cast<GtkWindow*>(g_list_model_get_item(tops, i));
        if (gtk_widget_get_visible(GTK_WIDGET(w)) && WEBKIT_IS_WEB_VIEW(gtk_window_get_child(w))) found = w;
        g_object_unref(w);
    }
    return found;
}

WebKitWebView* viewOf(GtkWindow* w) { return w ? WEBKIT_WEB_VIEW(gtk_window_get_child(w)) : nullptr; }

// The fake start page is on screen: loaded (not just requested: is_loading turns on asynchronously) and titled.
bool startPageShown(WebKitWebView* v) {
    if (!v || webkit_web_view_is_loading(v)) return false;
    const char* title = webkit_web_view_get_title(v);
    return title && std::string(title) == "Fake login";
}

std::set<std::string> parts(const std::string& jar) {
    std::set<std::string> out;
    for (size_t at = 0; at <= jar.size();) {
        size_t end = jar.find("; ", at);
        if (end == std::string::npos) end = jar.size();
        if (end > at) out.insert(jar.substr(at, end - at));
        at = end + 2;
    }
    return out;
}

bool pumpUntil(const std::function<bool()>& cond, std::chrono::milliseconds limit) {
    st::Dispatcher::pump(limit, cond);
    return cond();
}

// The window's picture, as GTK renders it (the web view included).
bool savePicture(GtkWindow* w, const std::string& file) {
    GtkWidget* widget = GTK_WIDGET(w);
    const int width = gtk_widget_get_width(widget), height = gtk_widget_get_height(widget);
    if (width <= 0 || height <= 0) return false;
    GdkPaintable* paintable = gtk_widget_paintable_new(widget);
    GtkSnapshot* snap = gtk_snapshot_new();
    gdk_paintable_snapshot(paintable, snap, width, height);
    GskRenderNode* node = gtk_snapshot_free_to_node(snap);
    bool ok = false;
    if (node) {
        GskRenderer* renderer = gtk_native_get_renderer(GTK_NATIVE(w));
        const graphene_rect_t bounds = GRAPHENE_RECT_INIT(0, 0, static_cast<float>(width), static_cast<float>(height));
        GdkTexture* tex = renderer ? gsk_renderer_render_texture(renderer, node, &bounds) : nullptr;
        if (tex) {
            ok = gdk_texture_save_to_png(tex, file.c_str());
            g_object_unref(tex);
        }
        gsk_render_node_unref(node);
    }
    g_object_unref(paintable);
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    std::string shot;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--shot") == 0) shot = argv[i + 1];

    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("shadetube-login-test-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    setenv("SHADETUBE_DATA_DIR", dir.c_str(), 1);
    if (!gtk_init_check()) {
        std::printf("no display\n");
        return 1;
    }
    st::log::init();
    st::ThreadPool pool(2);
    st::ThreadPool::setShared(&pool);
    st::Dispatcher::init();

    FakeServer server;
    if (!server.start()) {
        std::printf("server failed\n");
        return 1;
    }
    setenv("SHADETUBE_LOGIN_TEST_URL", server.url("/login").c_str(), 1);
    setenv("SHADETUBE_LOGIN_TEST_COOKIE_URL", server.url("/").c_str(), 1);

    std::printf("sign-in:\n");
    {
        std::optional<std::string> result;
        const std::filesystem::path profile = dir / "login-1";
        st::app::LoginWindow::open(nullptr, profile.wstring(), sessionSpec(server),
                                   [&](std::string c) { result = std::move(c); });
        GtkWindow* w = nullptr;
        check(pumpUntil([&] { return (w = loginWindow()) != nullptr; }, 5s), "window opened");
        WebKitWebView* view = viewOf(w);
        check(pumpUntil([&] { return server.logins > 0 && startPageShown(view); }, 20s),
              "start page loaded (" + server.url("/login") + ")");
        const char* title = view ? webkit_web_view_get_title(view) : nullptr;
        check(title && std::string(title) == "Fake login", std::string("page title: ") + (title ? title : "-"));
        if (!shot.empty()) {
            pumpUntil([] { return false; }, 1500ms);   // the page painted
            check(savePicture(w, shot), "picture saved: " + shot);
        }
        check(!result, "no result before the cookie");

        webkit_web_view_load_uri(view, server.url("/other").c_str());
        pumpUntil([&] { return result.has_value(); }, 2s);
        check(!result, "another cookie is not taken");

        webkit_web_view_load_uri(view, server.url("/set").c_str());
        check(pumpUntil([&] { return result.has_value(); }, 10s), "onDone called after the cookie was set");
        check(result && *result == kFakeCookie, "the fake cookie's value handed back");
        check(pumpUntil([] { return loginWindow() == nullptr; }, 3s), "window closed");
        check(std::filesystem::exists(profile / "data"), "browser profile in the login's folder");
    }

    std::printf("closed by the user:\n");
    {
        std::optional<std::string> result;
        st::app::LoginWindow::open(nullptr, (dir / "login-2").wstring(), sessionSpec(server),
                                   [&](std::string c) { result = std::move(c); });
        GtkWindow* w = nullptr;
        check(pumpUntil([&] { return (w = loginWindow()) != nullptr; }, 5s), "window opened");
        check(pumpUntil([&] { return startPageShown(viewOf(w)); }, 20s), "start page loaded");
        gtk_window_close(w);
        check(pumpUntil([&] { return result.has_value(); }, 5s), "onDone called");
        check(result && result->empty(), "with an empty cookie (a fresh profile has none)");
        check(pumpUntil([] { return loginWindow() == nullptr; }, 3s), "window closed");
    }

    std::printf("whole jar (SAPISID + SID):\n");
    {
        std::optional<std::string> result;
        st::app::LoginSpec spec;
        spec.title = L"login_test";
        spec.startUrl = server.url("/yt");
        spec.cookieUrl = server.url("/");
        spec.required = {"SAPISID", "SID"};
        spec.wholeJar = true;
        spec.logTag = "login_test";
        st::app::LoginWindow::open(nullptr, (dir / "login-yt").wstring(), spec, [&](std::string c) { result = std::move(c); });
        check(pumpUntil([&] { return result.has_value(); }, 20s), "onDone called");
        check(server.yt2 > 0, "not finished on the first page (SAPISID came with the second)");
        check(result && parts(*result) == std::set<std::string>{"PREF=f6=40000000", "SID=fake-sid", "SAPISID=fake-sapisid/A"},
              "every cookie of the site, HttpOnly ones too");
        check(pumpUntil([] { return loginWindow() == nullptr; }, 3s), "window closed");
    }

    std::printf("\n%s\n", g_failures ? "login checks FAILED" : "all login checks passed");
    st::Dispatcher::shutdown();
    st::ThreadPool::setShared(nullptr);
    st::log::shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return g_failures ? 3 : 0;
}
