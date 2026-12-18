#pragma once

// A native popup menu on Linux (a GtkPopoverMenu): for small windows whose drawn menus (ui/Popups) would not fit, the
// mini player. Windows uses its own native menus (TrackPopupMenuEx) in place.

#ifndef _WIN32

#include "gfx/Types.h"

#include <functional>
#include <string>
#include <vector>

namespace st::ui {

class Window;

namespace nativemenu {

struct Item {
    int id = 0;               // > 0 (or action set); 0 without action/submenu: a separator
    std::wstring label;
    std::string accel;        // a key accelerator shown at the right ("<Control>1"); empty: none
    bool checkable = false;   // a check box (checked: ticked)
    bool radio = false;       // a radio dot instead (checked: the group's pick)
    bool checked = false;
    std::string icon;         // SVG icon name from gfx::Icons; empty: none
    std::wstring shortcutHint;// right-hand or muted display note when not expressed as accel
    std::wstring tooltip;     // hover tooltip (also for disabled items)
    bool enabled = true;
    bool destructive = false;
    std::function<void()> action;
    std::vector<Item> submenu;
};

// Pops up the menu at `anchor` (window DIPs); it may extend past the window. Returns at once; `chosen` runs later with
// the picked item's id, or 0 when the menu closed without a pick.
void popup(Window* window, gfx::Point anchor, const std::vector<Item>& items, std::function<void(int id)> chosen);

} // namespace nativemenu
} // namespace st::ui

#endif
