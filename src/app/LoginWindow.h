#pragma once
// A sign-in window that hands back cookies. A LoginSpec says what it shows: the start page, the URL whose cookies are
// read, the cookies that end the sign-in once they are all set, and whether the answer is the first one's value or
// every cookie of that URL as one Cookie header. The user signs in on the site itself: no credentials pass through
// ShadeTube. Its user: the YouTube Music history (app/YtmHistory), a Google sign-in whose youtube.com cookies are
// handed back as one Cookie header.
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
    std::string logTag = "login";        // the log channel (cookie values are never logged)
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
    // The sign-in `spec` describes. Windows: a modal WebView2 window centered over `parentHwnd`, its browser profile in
    // `userDataDir` (the caller's folder for this sign-in); needs the Evergreen WebView2 Runtime (missing: a hint is
    // logged, onDone("")). Linux (LoginWindow_linux.cpp): a GTK window with a WebKitGTK 6.0 view; `parentHwnd` is the
    // parent GtkWindow* (or null), the profile is a WebKitNetworkSession in `userDataDir`. Android
    // (LoginWindow_android.cpp): the activity's full-screen WebView. macOS: not yet (onDone("") on the next turn,
    // logged).
    // Once the required cookies are set, calls onDone(required[0]'s value, or with wholeJar the Cookie header) on the
    // UI thread and closes; onDone("") when the window is closed first or the browser fails.
    // Dev / tests (Windows, Linux): spec.startUrlEnv / cookieUrlEnv name environment variables that point it at a local
    // page.
    // Self-owning: the instance frees itself once finished. Call only from the UI (STA) thread.
    static void open(void* parentHwnd, std::wstring userDataDir, LoginSpec spec, std::function<void(std::string)> onDone);
};

} // namespace st::app
