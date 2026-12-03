#pragma once
// macOS only (MacMenu.mm): the menu bar's application and Window menus, which also give ⌘Q, ⌘, ⌘H and ⌘M. Without a
// registered GtkApplication (no D-Bus session on macOS) GTK sets up no menu bar of its own.
#ifdef __APPLE__
namespace st::app::mac {

// UI thread, once the app context (quitApp, the main window) is set up.
void installMenu();

} // namespace st::app::mac
#endif
