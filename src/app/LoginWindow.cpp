#include "app/LoginWindow.h"

#include "core/Dispatcher.h"
#include "core/Env.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#include <windows.h>
#include <wrl.h>
// <wrl.h> must precede <WebView2.h>
#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

#include <string>
#include <utility>
#include <vector>

namespace st::app {
namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

constexpr wchar_t kClassName[] = L"ShadeTube.LoginWindow";
// Spotify sets sp_dc on .spotify.com after sign-in; open.spotify.com can read it. We land the WebView there.
constexpr char kStartUrl[] = "https://accounts.spotify.com/en/login?continue=https%3A%2F%2Fopen.spotify.com%2F";
constexpr char kCookieUrl[] = "https://open.spotify.com";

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

std::string takeUtf8(LPWSTR s) {
    if (!s) return {};
    std::string out = toUtf8(s);
    CoTaskMemFree(s);
    return out;
}

// One live login session. Self-owning: frees itself (deferred) once finished.
class Impl {
public:
    static void open(HWND parent, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone) {
        auto* self = new Impl(parent, std::move(userDataDir), std::move(spec), std::move(onDone));
        if (!self->createWindow()) {
            self->finish({}); // finish() defers deletion
        }
    }

private:
    Impl(HWND parent, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone)
        : parent_(parent), userDataDir_(std::move(userDataDir)), spec_(std::move(spec)), onDone_(std::move(onDone)) {
        // Dev / tests: a local page instead of the real sign-in (tests never sign in anywhere).
        if (!spec_.startUrlEnv.empty())
            if (std::string v = envVar(spec_.startUrlEnv.c_str()); !v.empty()) {
                ST_LOG_INFO(spec_.logTag, "login window: dev start page {}", v);
                spec_.startUrl = std::move(v);
            }
        if (!spec_.cookieUrlEnv.empty())
            if (std::string v = envVar(spec_.cookieUrlEnv.c_str()); !v.empty()) spec_.cookieUrl = std::move(v);
    }

    bool createWindow() {
        static const ATOM atom = [] {
            WNDCLASSEXW wc{sizeof wc};
            wc.lpfnWndProc = &Impl::wndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
            wc.lpszClassName = kClassName;
            wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
            return RegisterClassExW(&wc);
        }();
        if (!atom) return false;

        // Center a 520x760 client area over the parent (or the work area).
        RECT pr{};
        if (parent_ && GetWindowRect(parent_, &pr)) {
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &pr, 0);
        }
        RECT wr{0, 0, 520, 760};
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        const int w = wr.right - wr.left, h = wr.bottom - wr.top;
        const int x = pr.left + ((pr.right - pr.left) - w) / 2;
        const int y = pr.top + ((pr.bottom - pr.top) - h) / 2;

        hwnd_ = CreateWindowExW(0, kClassName, spec_.title.c_str(), WS_OVERLAPPEDWINDOW, x, y, w, h, parent_, nullptr,
                                GetModuleHandleW(nullptr), this);
        if (!hwnd_) return false;
        if (parent_) EnableWindow(parent_, FALSE); // modal
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
        createWebView();
        return true;
    }

    void createWebView() {
        // The login's own profile folder (one per account, app/Accounts): a second account signs in with an empty
        // cookie jar, so the accounts already saved are neither signed out nor captured again.
        // The app-wide proxy (core/Proxy): the browser goes through the same bridge as the rest of the app (its user
        // name / password stay with the bridge, so WebView2 never asks), or direct for Kapalı; Sistem: Windows' own.
        // Read when the browser starts: a login window already open keeps its way until it is closed.
        ComPtr<CoreWebView2EnvironmentOptions> options;
        if (const std::wstring args = proxy::browserArguments(); !args.empty()) {
            options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
            if (options) options->put_AdditionalBrowserArguments(args.c_str());
        }
        const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, userDataDir_.c_str(), options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [this](HRESULT r, ICoreWebView2Environment* env) -> HRESULT {
                    if (FAILED(r) || !env) {
                        // ERROR_INVALID_STATE: a browser of this profile still runs with other arguments (an older
                        // proxy setting); it ends with its last window.
                        ST_LOG_ERROR(spec_.logTag, "WebView2 environment failed: 0x{:08x}", static_cast<unsigned>(r));
                        finish({});
                        return S_OK;
                    }
                    env->CreateCoreWebView2Controller(
                        hwnd_, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                   [this](HRESULT r2, ICoreWebView2Controller* controller) -> HRESULT {
                                       return onController(r2, controller);
                                   })
                                   .Get());
                    return S_OK;
                })
                .Get());
        if (FAILED(hr)) {
            ST_LOG_ERROR(spec_.logTag,
                         "WebView2 not available (0x{:08x}). Install the Evergreen WebView2 Runtime.",
                         static_cast<unsigned>(hr));
            finish({});
        }
    }

    HRESULT onController(HRESULT r, ICoreWebView2Controller* controller) {
        if (FAILED(r) || !controller) {
            finish({});
            return S_OK;
        }
        controller_ = controller;
        resizeWebView();
        controller_->get_CoreWebView2(&webview_);
        if (!webview_) {
            finish({});
            return S_OK;
        }
        // Re-check for the cookie after every completed navigation (login redirects through several pages).
        EventRegistrationToken tok{};
        webview_->add_NavigationCompleted(
            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                    pollCookie();
                    return S_OK;
                })
                .Get(),
            &tok);
        // "Continue with Apple / Google / Facebook" opens a popup; keep it inside this same window so those
        // sign-in methods work (otherwise the flow would stall waiting for a window we never open).
        EventRegistrationToken nwr{};
        webview_->add_NewWindowRequested(
            Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [this](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                    LPWSTR uri = nullptr;
                    args->get_Uri(&uri);
                    args->put_Handled(TRUE);
                    if (uri && *uri) sender->Navigate(uri);
                    if (uri) CoTaskMemFree(uri);
                    return S_OK;
                })
                .Get(),
            &nwr);
        webview_->Navigate(toWide(spec_.startUrl).c_str());
        return S_OK;
    }

    void pollCookie() {
        ComPtr<ICoreWebView2_2> wv2;
        if (FAILED(webview_.As(&wv2)) || !wv2) return;
        ComPtr<ICoreWebView2CookieManager> mgr;
        if (FAILED(wv2->get_CookieManager(&mgr)) || !mgr) return;
        mgr->GetCookies(toWide(spec_.cookieUrl).c_str(),
                        Callback<ICoreWebView2GetCookiesCompletedHandler>(
                            [this](HRESULT r, ICoreWebView2CookieList* list) -> HRESULT {
                                if (FAILED(r) || !list || finished_) return S_OK;
                                std::vector<std::pair<std::string, std::string>> jar;
                                UINT count = 0;
                                list->get_Count(&count);
                                for (UINT i = 0; i < count; ++i) {
                                    ComPtr<ICoreWebView2Cookie> ck;
                                    if (FAILED(list->GetValueAtIndex(i, &ck)) || !ck) continue;
                                    LPWSTR name = nullptr;
                                    ck->get_Name(&name);
                                    LPWSTR value = nullptr;
                                    ck->get_Value(&value);
                                    std::string n = takeUtf8(name);
                                    std::string v = takeUtf8(value);
                                    if (!n.empty()) jar.emplace_back(std::move(n), std::move(v));
                                }
                                if (std::string got = loginCookies(spec_, jar); !got.empty()) finish(std::move(got));
                                return S_OK;
                            })
                            .Get());
    }

    void resizeWebView() {
        if (!controller_ || !hwnd_) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        controller_->put_Bounds(rc);
    }

    void finish(std::string cookie) {
        if (finished_) return;
        finished_ = true;
        cookie_ = std::move(cookie);
        if (!cookie_.empty())   // never the value itself
            ST_LOG_INFO(spec_.logTag, "login: {} captured", spec_.wholeJar ? std::string("the session cookies") : spec_.required.front());
        // Tear down OUTSIDE the WebView2 event handler we're likely inside. Closing the controller synchronously
        // from a cookie/navigation callback makes EmbeddedBrowserWebView.dll fault (0xC0000005): it keeps using
        // the controller after our handler returns. Posting defers teardown to a clean UI-thread turn.
        Dispatcher::post([this] { teardown(); });
    }

    void teardown() {
        if (parent_) {
            EnableWindow(parent_, TRUE);
            SetForegroundWindow(parent_);
        }
        if (controller_) controller_->Close();
        controller_.Reset();
        webview_.Reset();
        if (hwnd_) {
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        auto cb = std::move(onDone_);
        std::string cookie = std::move(cookie_);
        if (cb) cb(std::move(cookie));
        delete this;
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) {
            switch (msg) {
            case WM_SIZE:
                self->resizeWebView();
                return 0;
            case WM_CLOSE:
                self->finish({});
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND parent_ = nullptr;
    std::wstring userDataDir_;
    LoginSpec spec_;
    HWND hwnd_ = nullptr;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> webview_;
    std::function<void(std::string)> onDone_;
    std::string cookie_;
    bool finished_ = false;
};

} // namespace

void LoginWindow::open(void* parentHwnd, std::wstring userDataDir, std::function<void(std::string)> onDone) {
    Impl::open(reinterpret_cast<HWND>(parentHwnd), std::move(userDataDir), spotifySpec(), std::move(onDone));
}

void LoginWindow::open(void* parentHwnd, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone) {
    Impl::open(reinterpret_cast<HWND>(parentHwnd), std::move(userDataDir), std::move(spec), std::move(onDone));
}

} // namespace st::app
