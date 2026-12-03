#pragma once
// What the keyboard shortcuts do (app side of app/Shortcuts): the handlers of the actions, the key dispatch of the
// main window and the mini player, the global hotkeys (RegisterHotKey on the main window) and the startup work of
// the system features (binding cleanup, the "Windows ile başlat" Run value). UI thread only.
#include "app/Shortcuts.h"
#include "ui/Widget.h"

#ifdef _WIN32
#include <windows.h>   // HWND / WPARAM of the global hotkeys (Linux: UINT and VK_* come through app/Shortcuts.h)
#endif

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace st::app::commands {

enum class Scope { Main, Mini };

// Runs an action now. False when it can't do anything at the moment (e.g. the lyrics view isn't available), so the
// key press may still go elsewhere.
bool run(std::string_view id);
// App-provided handlers for what only App can do (its windows, the mini player, Now Playing). Override the
// built-in ones; cleared by clearHandlers() before App goes away.
void setHandler(std::string_view id, std::function<bool()> fn);
void clearHandlers();
// A key press no widget took (Window::onKey). `inTextField`: a text field has focus, only kInText actions run.
// Auto-repeat runs only kRepeat actions (the others swallow it, so holding Ctrl+L doesn't flip the heart 20 times).
bool dispatchKey(const ui::KeyEvent& e, Scope scope, bool inTextField);

// ---- Global hotkeys (Settings::shortcuts "global:<id>") -------------------------------------------------------------
#ifdef _WIN32
void initGlobalHotkeys(HWND hwnd);   // App, once the main window exists (it lives for the whole run)
#else
// Linux: no system-wide hotkeys (Wayland gives apps none; the media keys reach ShadeTube through MPRIS). These are
// no-ops there and Ayarlar › KLAVYE hides the "Genel kısayollar" group.
void initGlobalHotkeys(void* window);
#endif
// Re-registers every global binding (after a change in Ayarlar). A combo another app already holds fails:
// globalHotkeyFailed() tells which.
void applyGlobalHotkeys();
bool globalHotkeyFailed(std::string_view id);
// The system takes global shortcuts from the app (Windows: always): Ayarlar › KLAVYE offers the "Genel kısayollar"
// group only then.
bool globalHotkeysAvailable();
#ifdef _WIN32
bool handleHotkey(WPARAM id);        // WM_HOTKEY; true when it was one of ours
#endif
void shutdownGlobalHotkeys();

// The in-app key combo bound to an action, as menus show it right-aligned ("Ctrl+L"); "" when unbound.
std::wstring shortcutHint(std::string_view id);
// A tooltip that names the action's key after its label, as menus do ("Sonraki   Ctrl+→"): the Window looks the key up
// when the tooltip shows (ui::Window::setTooltipHintResolver, installed by App), so a rebound key shows at once and
// an unbound action shows the label alone.
inline std::wstring keyTip(std::wstring label, std::string_view id) {
    label += L"\t@";
    label.append(id.begin(), id.end());
    return label;
}

// ---- System features --------------------------------------------------------------------------------------------------
// App startup: drops invalid / duplicate bindings and keeps the Run value in line with Settings::startWithWindows.
void initSystemFeatures();
// The exe Windows should start at sign-in: the installed copy when there is one, else the running exe.
std::filesystem::path autostartExe();

} // namespace st::app::commands
