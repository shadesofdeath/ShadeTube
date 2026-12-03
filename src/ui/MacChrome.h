#pragma once
// macOS only (MacChrome.mm): the system's traffic lights on a window with a self-drawn title bar.
#ifdef __APPLE__
#include <gdk/gdk.h>

namespace st::ui::mac {

// The width (DIPs from the left edge) the traffic lights take, which the title bar leaves free.
inline constexpr float kTrafficLightsWidth = 78.f;

// Shows the close / minimize / zoom buttons over the top left of the window's content. False when the surface has no
// NSWindow (yet).
bool showTrafficLights(GdkSurface* surface);

// A ⌘ key press GTK received: the menu bar item with that key equivalent runs (GTK reads key events before AppKit, so
// the menus never see them). True when an item took it.
bool performMenuKeyEquivalent(unsigned keyval, GdkModifierType state);

} // namespace st::ui::mac
#endif
