#pragma once
// macOS: desktop notifications through UserNotifications (UNUserNotificationCenter), for app/SongNotifier_linux.cpp in
// place of GNotification (which needs the GtkApplication registered on a session bus: never on macOS).
//
// UserNotifications needs an app bundle: a bare build-dir binary has no bundle identifier, and available() is false
// there (make-app.sh wraps a build into ShadeTube.app). The first show() asks for permission (macOS's own prompt);
// once denied, show() only logs. Notifications are silent; the same id replaces the one on screen.
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace st::app::macnotify {

struct Button {
    std::string action;   // what the handler gets
    std::string label;    // translated
};

bool available();
// image: a JPEG / PNG on disk ("" = none), copied (the system moves an attachment's file into its own store).
// target: handed back with the action (the song's key: a stale notification never acts on another song).
void show(const std::string& id, const std::string& title, const std::string& body, const std::filesystem::path& image,
          const std::vector<Button>& buttons, const std::string& target);
void withdraw(const std::string& id);
// A click: a Button's action, or "" for the notification's body. Called on the UI thread (Dispatcher::post).
void setHandler(std::function<void(const std::string& action, const std::string& target)> handler);

} // namespace st::app::macnotify
