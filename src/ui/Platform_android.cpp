// Android's halves of the clipboard, the native menu and the file dialogs (ui/Clipboard.h, ui/NativeMenu.h,
// ui/FileDialog.h). The desktop settings the widgets follow (ui::sys) are in Window_android.cpp.
#include "core/Android.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Clipboard.h"
#include "ui/FileDialog.h"
#include "ui/NativeMenu.h"
#include "ui/Popups.h"

namespace st::ui {

namespace clipboard {

void setText(Window*, const std::wstring& text) {
    JNIEnv* e = android::env();
    if (!e) return;
    jstring s = android::newString(e, toUtf8(text));
    android::callVoid("setClipboard", "(Ljava/lang/String;)V", s);
    e->DeleteLocalRef(s);
}

void readText(Window*, std::function<void(std::wstring text)> done) {
    if (done) done(toWide(android::callString("getClipboard", "()Ljava/lang/String;")));
}

bool setImage(const uint8_t*, int, int, int) { return false; }

} // namespace clipboard

// The app's own menu (ui/Popups) at the anchor: Android has no native popup menu for a drawn surface.
namespace nativemenu {

void popup(Window* window, gfx::Point anchor, const std::vector<Item>& items, std::function<void(int id)> chosen) {
    std::vector<MenuItem> menu;
    for (const Item& it : items) {
        if (it.id == 0) {
            menu.push_back(MenuItem::sep());
            continue;
        }
        MenuItem m;
        m.label = it.label;
        m.checked = it.checked;
        m.action = [chosen, id = it.id] {
            if (chosen) chosen(id);
        };
        menu.push_back(std::move(m));
    }
    Menu::open(window, anchor, std::move(menu));
}

} // namespace nativemenu

// ponytail: no file dialogs yet (every one is "cancelled"); the Storage Access Framework (ACTION_OPEN_DOCUMENT /
// CREATE_DOCUMENT / OPEN_DOCUMENT_TREE through the activity) when import / export / local folders are wanted on Android.
namespace filedialog {

std::filesystem::path save(Window*, const Options& o) {
    ST_LOG_INFO("ui", "file dialog \"{}\": not available on Android yet", toUtf8(o.title));
    return {};
}

std::vector<std::filesystem::path> open(Window*, const Options& o, bool) {
    ST_LOG_INFO("ui", "file dialog \"{}\": not available on Android yet", toUtf8(o.title));
    return {};
}

std::filesystem::path folder(Window*, const Options& o) {
    ST_LOG_INFO("ui", "folder dialog \"{}\": not available on Android yet", toUtf8(o.title));
    return {};
}

} // namespace filedialog

} // namespace st::ui
