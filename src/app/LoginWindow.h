#pragma once
// Sign-in windows that hand back cookies. Spotube-style Spotify login: a WebView2 window shows accounts.spotify.com;
// when the user signs in, Spotify sets the long-lived `sp_dc` cookie on .spotify.com. We watch for it and hand it back
// — that cookie is all Auth needs to mint web-player tokens. No credentials ever pass through ShadeTube.
// The same window serves other sign-ins through a LoginSpec (the YouTube Music history: app/YtmHistory, a Google
// sign-in whose youtube.com cookies are handed back as one Cookie header).
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace st::app {

// What a sign-in window opens and which cookies end it.
struct LoginSpec {
    std::wstring title;                  // the window's title (translated)
    std::string startUrl;                // the first page
    std::string cookieUrl;               // whose cookies are read: every cookie the browser would send to this URL
    std::vector<std::string> required;   // the sign-in is done once all of these cookies are set (non-empty)
    // false: hand back required[0]'s value; true: every cookie for cookieUrl as a Cookie header ("a=1; b=2").
    bool wholeJar = false;
    std::string logTag = "spotify";      // the log channel (cookie values are never logged)
    // Dev / tests: environment variables that replace startUrl / cookieUrl when set ("" = none).
    std::string startUrlEnv, cookieUrlEnv;
};

// The sign-in's answer from the cookies the browser holds for spec.cookieUrl (in the browser's order): "" until every
// required cookie is set; then required[0]'s value, or with wholeJar every cookie as a Cookie header. Shared by the
// platforms' windows (and their tests).
inline std::string loginCookies(const LoginSpec& spec, const std::vector<std::pair<std::string, std::string>>& jar) {
    if (spec.required.empty()) return {};
    auto value = [&jar](const std::string& name) -> const std::string* {
        for (const auto& [n, v] : jar)
            if (n == name && !v.empty()) return &v;
        return nullptr;
    };
    for (const auto& r : spec.required)
        if (!value(r)) return {};
    if (!spec.wholeJar) return *value(spec.required.front());
    std::string out;
    for (const auto& [n, v] : jar) {
        if (n.empty()) continue;
        if (!out.empty()) out += "; ";
        out += n;
        out += '=';
        out += v;
    }
    return out;
}

class LoginWindow {
public:
    // Spotify: opens a modal WebView2 window centered over `parentHwnd`, its browser profile in `userDataDir` (a folder
    // of its own per login: Session::beginLogin). When the sp_dc cookie is captured, calls onDone(sp_dc) on the UI
    // thread and closes; if the user closes the window first, calls onDone("").
    // Requires the Evergreen WebView2 Runtime; if it's missing, onDone("") is invoked and a hint is logged.
    // Linux (LoginWindow_linux.cpp): a GTK window with a WebKitGTK 6.0 view; `parentHwnd` is the parent GtkWindow* (or
    // null), the profile is a WebKitNetworkSession in `userDataDir`. Dev: SHADETUBE_LOGIN_URL / SHADETUBE_LOGIN_COOKIE_URL.
    // Self-owning: the instance frees itself once finished. Call only from the UI (STA) thread.
    static void open(void* parentHwnd, std::wstring userDataDir, std::function<void(std::string spDc)> onDone);

    // Any sign-in, as `spec` describes it: onDone(required[0]'s value, or with wholeJar the Cookie header) once the
    // required cookies are set, onDone("") when the window is closed first or the browser fails. Windows and Linux;
    // macOS: not yet (onDone("") on the next turn, logged).
    static void open(void* parentHwnd, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone);
};

} // namespace st::app
