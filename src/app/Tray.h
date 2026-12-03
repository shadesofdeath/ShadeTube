#pragma once
// System tray (notification area) icon: app icon + "ShadeTube / <track>" tooltip, left click restores the app,
// right click opens a native Turkish menu (Oynat/Duraklat, Sonraki, Önceki, Gizli oturum, ShadeTube'a destek ol, ShadeTube'u göster,
// Çıkış).
//
// The icon lives for the whole app lifetime (not only while the window is hidden): with the mini player open
// the main window is hidden and the mini player is a tool window, so the tray icon is the app's only taskbar
// presence; it also makes "close to tray" discoverable before the user turns it on.
//
// Owns a hidden top-level window for the callbacks (a message-only window would miss the "TaskbarCreated"
// broadcast that tells us to re-add the icon after Explorer restarts). UI thread only.
//
// Linux (Tray_linux.cpp): a StatusNotifierItem (org.kde.StatusNotifierItem + a com.canonical.dbusmenu menu) when the
// desktop has a StatusNotifierWatcher (KDE, Ubuntu's GNOME with its AppIndicator extension, ...); added() is false on a
// desktop without one (stock GNOME), so "close to tray" stays off there. balloon() is a desktop notification
// (GNotification) either way.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace st::app {

class Tray {
public:
    enum class Command { TogglePlay, Next, Previous, Show, Quit, PrivateSession, Support };
    struct MenuState {
        bool playing = false;    // "Duraklat" instead of "Oynat"
        bool hasTrack = false;   // transport items enabled
        bool privateSession = false;   // "Gizli oturum" checked (app/PrivateSession)
    };

    explicit Tray(bool darkMenus);   // native menus follow the app theme (process-wide uxtheme app mode)
    ~Tray();
    Tray(const Tray&) = delete;
    Tray& operator=(const Tray&) = delete;

    bool added() const { return added_; }
    // The desktop shows tray icons at all (Ayarlar hides the tray options when not). Windows: the notification area is
    // always there. Linux: a StatusNotifierWatcher with a host took a ShadeTube tray icon (stock GNOME has none).
#ifdef _WIN32
    static bool shownInDesktop() { return true; }
#else
    static bool shownInDesktop();
#endif
    // Tooltip text (the shell caps it at 127 characters; longer text is cut with an ellipsis).
    void setTooltip(const std::wstring& tip);
    // Notification balloon (Windows 10/11 shows it as a toast from the app). `error` = error icon.
    void balloon(const std::wstring& title, const std::wstring& text, bool error = false);
    // Live theme switch: the tray menu (and every native popup menu of the process) follows the new mode.
    void setDarkMenus(bool dark);
    // The icon's accent (0xRRGGBB; winshell::kLogoAccent = the exe's own icon): re-rendered and swapped in place
    // (NIM_MODIFY) when it changes.
    void setAccent(uint32_t rgb);
#ifdef _WIN32
    // One-color icon (Settings::trayIconMono): white on a dark taskbar, near-black on a light one, following Windows'
    // mode live. Off: the app icon in the accent.
    void setMono(bool on);
#endif

    std::function<void()> onActivate;              // left click / keyboard select
    std::function<MenuState()> menuState;          // queried right before the menu opens
    std::function<void(Command)> onCommand;

private:
#ifdef _WIN32
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    bool add();                                    // NIM_ADD + NIM_SETVERSION (logs the result)
    void loadIcon();
    void refreshIcon();                            // loadIcon + NIM_MODIFY
    void showMenu(POINT anchor);
    void run(const std::function<void()>& fn) const;   // exceptions never escape into the shell

    HWND hwnd_ = nullptr;
    HICON icon_ = nullptr;
    UINT taskbarCreated_ = 0;
    bool mono_ = false;                            // setMono
    bool monoLight_ = false;                       // the light taskbar the mono icon was drawn for
#else
public:
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
    void run(const std::function<void()>& fn) const;
#endif
    uint32_t accent_;                              // the icon's color (setAccent)
    std::wstring tip_;
    bool added_ = false;
};

} // namespace st::app
