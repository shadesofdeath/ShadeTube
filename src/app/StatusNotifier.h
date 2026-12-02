#pragma once
// Linux only: the tray icon as a StatusNotifierItem (KDE / freedesktop spec; Ubuntu's GNOME shows it through its
// AppIndicator extension, stock GNOME has no tray) with its menu over com.canonical.dbusmenu. App/Tray_linux.cpp uses it.
//
// The item lives at /StatusNotifierItem on the session bus under org.kde.StatusNotifierItem-<pid>-1 (in a Flatpak the
// unique name: the watcher takes the sender + path) and registers with org.kde.StatusNotifierWatcher whenever a watcher
// appears (also after the shell restarts). The icon is assets/logo/app-icon.svg in the accent, rendered with librsvg as
// IconPixmap (22..64 px); the tooltip is "ShadeTube" + the playing song. Left click = onActivate, the menu's items =
// onCommand (the same items as the Windows tray menu). UI thread (GLib main context) only.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace st::app::sni {

enum class Command { TogglePlay, Next, Previous, Show, Quit, PrivateSession, Support };
struct MenuState {
    bool playing = false;
    bool hasTrack = false;
    bool privateSession = false;
};

class Item {
public:
    Item();
    ~Item();
    Item(const Item&) = delete;
    Item& operator=(const Item&) = delete;

    void start();                          // exports the item and watches for a StatusNotifierWatcher
    void setTooltip(const std::string& text);   // "ShadeTube\n<song>" (first line = title)
    void setAccent(uint32_t rgb);          // 0xRRGGBB, the logo mark's color
    bool registered() const;

    std::function<void()> onActivate;
    std::function<MenuState()> menuState;  // asked before the menu shows
    std::function<void(Command)> onCommand;
    std::function<void(bool registered)> onRegistered;   // a watcher took the item / went away

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace st::app::sni
