#pragma once
// Linux: the single running instance and what reaches it from outside (main_linux.cpp owns the GtkApplication).
//
// The GtkApplication (id io.github.shadesofdeath.ShadeTube; SHADETUBE_APP_ID for tests) owns that name on the session
// bus: a second launch finds it there and hands over what it was started for, then exits without UI:
//   - nothing / --autostart while one runs: activate (bring the app back; an autostart launch just exits);
//   - --open-link <url> or a bare link argument (the desktop file's %U): the "open-link" action;
//   - --command play-pause|next|previous|mini: the "command" action.
// Notifications use the "show-window" action for their body. Everything arrives on the UI thread (the GLib main
// context) and is queued until App has set its handlers (a launch while the first one is still starting).
//
// Exit, as on Windows: App's first step on the way out is beginExit(), which gives the bus name up, so a launch from
// then on becomes the new instance instead of activating a window that is going away. That launch then waits (up to
// 20 s) for the old process to finish writing its files: a lock on <data>/instance.lock that the process holds until
// its very end (released by the kernel even on a crash).
//
// Windows keeps main.cpp's mutex and window messages; nothing here is compiled there.
#include <functional>
#include <string>

namespace st::app::instance {

inline constexpr const char* kDefaultAppId = "io.github.shadesofdeath.ShadeTube";
std::string appId();   // SHADETUBE_APP_ID (a valid D-Bus name) or kDefaultAppId

struct Handlers {
    std::function<void()> activate;                            // bring the app back (tray / mini player aware)
    std::function<void(const std::wstring& link)> openLink;    // a shadetube: / Spotify / YouTube link
    std::function<void(const std::wstring& command)> command;  // winshell::parseCommand() name
};
// App's constructor / destructor (UI thread). Requests queued before the handlers existed are delivered (posted) now.
void setHandlers(Handlers h);
void clearHandlers();

// main_linux.cpp: what the GtkApplication received.
void deliverActivate();
void deliverOpenLink(std::wstring link);
void deliverCommand(std::wstring command);

// App::~App's first step: later launches stop talking to this process (see above).
void beginExit();
bool exiting();

} // namespace st::app::instance
