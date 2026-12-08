// login_test (Windows) - app/LoginWindow.cpp, the WebView2 login window, against a fake local page.
//
// Never signs in anywhere: the LoginSpec's start / cookie URLs (in check 1 through the environment variables the spec
// names, the dev override) point the window at a server on 127.0.0.1. Checks:
//   1. a value-only spec: a page that sets a fake `session` cookie -> onDone gets the value only;
//   2. a whole-jar spec (the YouTube Music history's): cookies set over two pages -> onDone gets every cookie of the
//      site once SAPISID and SID are both there, not before;
//   3. a spec whose required cookies never come: closing the window calls onDone("").
// Each window has its own WebView2 profile in a temp folder, removed afterwards. Needs the WebView2 Runtime and a
// desktop session. Exit codes: 0 ok, 1 setup failed, 3 a check failed.
#include "app/LoginWindow.h"
#include "core/Dispatcher.h"
#include "../TestSocket.h"
#include "../TestEnv.h"

#include <objbase.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <format>
#include <set>
#include <string>
#include <thread>

using namespace st;
using namespace st::app;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

// Routes: /one -> sets session; /yt -> sets PREF and SID, then the page moves on to /yt2 -> sets SAPISID; /none -> sets
// nothing. Every answer is a small HTML page.
class Pages {
public:
    ~Pages() { stop(); }
    bool start() {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (listen_ == INVALID_SOCKET || bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listen_, 16) != 0)
            return false;
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() {
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
    }
    std::string base() const { return std::format("http://127.0.0.1:{}", port_); }
    std::atomic<int> yt2Hits{0};

private:
    void loop() {
        for (;;) {
            const SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            setRecvTimeout(c, 5000);
            serve(c);
            closesocket(c);
        }
    }
    void reply(SOCKET c, const std::string& body, const std::string& cookies = {}) {
        const std::string all = std::format("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: {}\r\n"
                                            "Cache-Control: no-store\r\n{}Connection: close\r\n\r\n{}",
                                            body.size(), cookies, body);
        send(c, all.data(), static_cast<int>(all.size()), 0);
    }
    void serve(SOCKET c) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0 || req.size() > 65536) return;
            req.append(buf, static_cast<size_t>(n));
        }
        const size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        const std::string path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        if (path == "/one") {
            reply(c, "<p>signed in</p>", "Set-Cookie: session=FAKE-session-for-tests; Path=/\r\n");
        } else if (path == "/yt") {
            // The first page: part of the session only; a moment later the next page brings the rest.
            reply(c, "<p>step 1</p><script>setTimeout(() => location.href = '/yt2', 400)</script>",
                  "Set-Cookie: PREF=f6=40000000; Path=/\r\nSet-Cookie: SID=fake-sid; Path=/; HttpOnly\r\n");
        } else if (path == "/yt2") {
            ++yt2Hits;
            reply(c, "<p>step 2</p>", "Set-Cookie: SAPISID=fake-sapisid/A; Path=/\r\n");
        } else {
            reply(c, "<p>nothing here</p>");
        }
    }
    SOCKET listen_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::thread thread_;
};

template <class Pred>
bool pumpUntil(Pred pred, int timeoutMs) {
    const auto end = testenv::tickMs() + static_cast<unsigned long long>(timeoutMs);
    while (!pred()) {
        if (testenv::tickMs() >= end) return false;
        testenv::pumpUi();
        if (pred()) break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
    }
    return true;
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

} // namespace

int main() {
    testenv::utf8Console();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    Dispatcher::init();
    Pages pages;
    if (!pages.start()) {
        std::printf("could not start the local server\n");
        return 1;
    }
    const auto root = testenv::tempDir() / std::format("shadetube_login_test_{}", testenv::pid());
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root);
    testenv::setEnv("SHADETUBE_DATA_DIR", root / "profile");

    // 1. A value-only spec whose start page comes from the variable it names: the value of `session` only.
    {
        std::printf("value only (session):\n");
        testenv::setEnv("SHADETUBE_LOGIN_TEST_URL", pages.base() + "/one");
        testenv::setEnv("SHADETUBE_LOGIN_TEST_COOKIE_URL", pages.base());
        LoginSpec s;
        s.title = L"login_test";
        s.startUrl = pages.base() + "/none";   // replaced by SHADETUBE_LOGIN_TEST_URL
        s.cookieUrl = pages.base();
        s.required = {"session"};
        s.logTag = "login_test";
        s.startUrlEnv = "SHADETUBE_LOGIN_TEST_URL";
        s.cookieUrlEnv = "SHADETUBE_LOGIN_TEST_COOKIE_URL";
        bool done = false;
        std::string got;
        LoginWindow::open(nullptr, (root / "one").wstring(), s,
                          [&](std::string v) { done = true, got = std::move(v); });
        check(pumpUntil([&] { return done; }, 60'000), "onDone called");
        check(got == "FAKE-session-for-tests", "the cookie's value only, the start page from the variable");
        check(!FindWindowW(L"ShadeTube.LoginWindow", nullptr), "the window is gone");
    }

    // 2. A whole jar (the YouTube Music history's spec, pointed at the local pages).
    {
        std::printf("whole jar (SAPISID + SID):\n");
        LoginSpec s;
        s.title = L"login_test";
        s.startUrl = pages.base() + "/yt";
        s.cookieUrl = pages.base();
        s.required = {"SAPISID", "SID"};
        s.wholeJar = true;
        s.logTag = "login_test";
        bool done = false;
        std::string got;
        LoginWindow::open(nullptr, (root / "yt").wstring(), s, [&](std::string v) { done = true, got = std::move(v); });
        check(pumpUntil([&] { return done; }, 60'000), "onDone called");
        check(pages.yt2Hits.load() >= 1, "not finished on the first page (SAPISID came with the second)");
        check(parts(got) == std::set<std::string>{"PREF=f6=40000000", "SID=fake-sid", "SAPISID=fake-sapisid/A"},
              "every cookie of the site, HttpOnly ones too");
        check(!FindWindowW(L"ShadeTube.LoginWindow", nullptr), "the window is gone");
    }

    // 3. The required cookies never come: closing the window ends it with "".
    {
        std::printf("closed before signing in:\n");
        LoginSpec s;
        s.title = L"login_test";
        s.startUrl = pages.base() + "/none";
        s.cookieUrl = pages.base();
        s.required = {"NEVER"};
        s.wholeJar = true;
        s.logTag = "login_test";
        bool done = false;
        std::string got = "x";
        LoginWindow::open(nullptr, (root / "none").wstring(), s, [&](std::string v) { done = true, got = std::move(v); });
        HWND w = nullptr;
        check(pumpUntil([&] { return (w = FindWindowW(L"ShadeTube.LoginWindow", nullptr)) != nullptr; }, 10'000), "the window opened");
        pumpUntil([] { return false; }, 2'000);   // the page loads; nothing to capture
        check(!done, "no cookie, still open");
        if (w) PostMessageW(w, WM_CLOSE, 0, 0);
        check(pumpUntil([&] { return done; }, 10'000) && got.empty(), "closing calls onDone(\"\")");
    }

    pages.stop();
    // The browser processes let go of their profiles a moment after the windows close.
    for (int i = 0; i < 20 && std::filesystem::exists(root); ++i) {
        std::filesystem::remove_all(root, ec);
        if (std::filesystem::exists(root)) pumpUntil([] { return false; }, 500);
    }
    Dispatcher::shutdown();
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nALL PASSED\n", g_failures);
    return g_failures ? 3 : 0;
}
