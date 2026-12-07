// Android side of app/LoginWindow.h: the activity opens a full-screen WebView (MainActivity.startLogin) at the spec's
// start page and watches the cookies of its cookie URL (CookieManager); once every required cookie is set, or when the
// user backs out, it hands the cookie header back (nativeLoginResult: "a=1; b=2", null = cancelled). The callback
// gets loginCookies() of that jar, "" when cancelled, on the UI thread, as on the desktop.
#include "app/LoginWindow.h"

#include "core/Android.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"

#include <memory>
#include <optional>

namespace st::app {

namespace {

struct Pending {
    LoginSpec spec;
    std::function<void(std::string)> onDone;
};
std::unique_ptr<Pending> g_pending;   // UI thread

LoginSpec spotifySpec() {
    LoginSpec s;
    s.title = tr(L"Spotify ile bağlan");
    s.startUrl = "https://accounts.spotify.com/en/login?continue=https%3A%2F%2Fopen.spotify.com%2F";
    s.cookieUrl = "https://open.spotify.com";
    s.required = {"sp_dc"};
    s.logTag = "spotify";
    return s;
}

std::vector<std::pair<std::string, std::string>> parseJar(const std::string& header) {
    std::vector<std::pair<std::string, std::string>> jar;
    size_t i = 0;
    while (i < header.size()) {
        size_t end = header.find(';', i);
        if (end == std::string::npos) end = header.size();
        std::string part = header.substr(i, end - i);
        i = end + 1;
        const size_t a = part.find_first_not_of(' ');
        if (a == std::string::npos) continue;
        part.erase(0, a);
        const size_t eq = part.find('=');
        if (eq == std::string::npos) continue;
        jar.emplace_back(part.substr(0, eq), part.substr(eq + 1));
    }
    return jar;
}

void finish(std::optional<std::string> header) {
    auto p = std::move(g_pending);
    if (!p) return;
    std::string cookie = header ? loginCookies(p->spec, parseJar(*header)) : std::string();
    ST_LOG_INFO(p->spec.logTag, "login window closed ({})", cookie.empty() ? "no sign-in" : "signed in");
    if (p->onDone) p->onDone(std::move(cookie));
}

} // namespace

void LoginWindow::open(void* parent, std::wstring userDataDir, std::function<void(std::string)> onDone) {
    open(parent, std::move(userDataDir), spotifySpec(), std::move(onDone));
}

void LoginWindow::open(void*, std::wstring, LoginSpec spec, std::function<void(std::string)> onDone) {
    if (g_pending) finish(std::nullopt);   // one login at a time: the previous one is cancelled
    JNIEnv* e = android::env();
    if (!e) {
        if (onDone) onDone({});
        return;
    }
    jclass stringClass = e->FindClass("java/lang/String");
    jobjectArray required = e->NewObjectArray(static_cast<jsize>(spec.required.size()), stringClass, nullptr);
    for (size_t i = 0; i < spec.required.size(); ++i) {
        jstring r = android::newString(e, spec.required[i]);
        e->SetObjectArrayElement(required, static_cast<jsize>(i), r);
        e->DeleteLocalRef(r);
    }
    jstring title = android::newString(e, toUtf8(spec.title));
    jstring start = android::newString(e, spec.startUrl);
    jstring cookieUrl = android::newString(e, spec.cookieUrl);
    g_pending = std::make_unique<Pending>(Pending{std::move(spec), std::move(onDone)});
    ST_LOG_INFO(g_pending->spec.logTag, "login window opened");
    android::callVoid("startLogin", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)V", title,
                      start, cookieUrl, required);
    for (jobject o : {static_cast<jobject>(title), static_cast<jobject>(start), static_cast<jobject>(cookieUrl),
                      static_cast<jobject>(required), static_cast<jobject>(stringClass)})
        e->DeleteLocalRef(o);
}

} // namespace st::app

extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeLoginResult(JNIEnv* env, jclass,
                                                                                                      jstring header) {
    std::optional<std::string> h;
    if (header) h = st::android::toUtf8(env, header);
    st::Dispatcher::post([h = std::move(h)] { st::app::finish(h); });
}
