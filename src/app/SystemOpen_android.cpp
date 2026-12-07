// Android side of app/SystemOpen.h: an ACTION_VIEW intent through the activity (a link opens in the browser or the app
// that claims it). Files and folders: ponytail, not opened yet (an app's private files need a FileProvider URI).
#include "app/SystemOpen.h"
#include "core/Android.h"
#include "core/Log.h"
#include "core/Utf.h"

#include <string>

namespace st::app::sysopen {

void url(std::string_view uri) {
    if (uri.empty() || uri.starts_with("ms-settings:")) return;
    JNIEnv* e = android::env();
    if (!e) return;
    jstring s = android::newString(e, uri);
    android::callVoid("openUrl", "(Ljava/lang/String;)V", s);
    e->DeleteLocalRef(s);
}

void url(std::wstring_view uri) { url(std::string_view(toUtf8(std::wstring(uri)))); }

void path(std::wstring_view file) {
    if (file.find(L"://") != std::wstring_view::npos) return url(file);
    ST_LOG_INFO("open", "opening files is not available on Android yet");
}

void folder(std::wstring_view) { ST_LOG_INFO("open", "opening folders is not available on Android yet"); }

void reveal(std::wstring_view) { ST_LOG_INFO("open", "showing files is not available on Android yet"); }

} // namespace st::app::sysopen
