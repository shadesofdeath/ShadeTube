// Tray on Linux (see Tray.h): balloon() is a desktop notification through the GtkApplication (GNotification: GNOME's
// org.gtk.Notifications, the notification portal in a Flatpak, org.freedesktop.Notifications elsewhere). The icon is a
// StatusNotifierItem where the desktop has a watcher (app/StatusNotifier); without one added() stays false and App
// keeps "close to tray" / "start in tray" off.
#include "app/Tray.h"

#include "app/StatusNotifier.h"
#include "core/Log.h"
#include "core/Utf.h"

#include <gio/gio.h>

#include <atomic>
#include <exception>

namespace st::app {

namespace {
std::atomic<int> g_shown{0};   // trays a StatusNotifierWatcher (with a host) took
}

bool Tray::shownInDesktop() { return g_shown.load() > 0; }

struct Tray::Impl {
    std::unique_ptr<sni::Item> item;
};

Tray::Tray(bool) : impl_(std::make_unique<Impl>()), accent_(0xDDFF47) {
    tip_ = L"ShadeTube";
    impl_->item = std::make_unique<sni::Item>();
    impl_->item->onActivate = [this] { run([this] {
        if (onActivate) onActivate();
    }); };
    impl_->item->menuState = [this] {
        sni::MenuState ms;
        if (menuState) {
            const MenuState m = menuState();
            ms.playing = m.playing;
            ms.hasTrack = m.hasTrack;
            ms.privateSession = m.privateSession;
        }
        return ms;
    };
    impl_->item->onCommand = [this](sni::Command c) {
        run([this, c] {
            if (!onCommand) return;
            switch (c) {
            case sni::Command::TogglePlay: onCommand(Command::TogglePlay); break;
            case sni::Command::Next: onCommand(Command::Next); break;
            case sni::Command::Previous: onCommand(Command::Previous); break;
            case sni::Command::Show: onCommand(Command::Show); break;
            case sni::Command::Quit: onCommand(Command::Quit); break;
            case sni::Command::PrivateSession: onCommand(Command::PrivateSession); break;
            case sni::Command::Support: onCommand(Command::Support); break;
            }
        });
    };
    impl_->item->onRegistered = [this](bool on) {
        if (on != added_) g_shown += on ? 1 : -1;
        added_ = on;
    };
    impl_->item->start();
}

Tray::~Tray() {
    impl_->item.reset();
    if (added_) --g_shown;
    if (GApplication* app = g_application_get_default()) g_application_withdraw_notification(app, "toast");
}

void Tray::run(const std::function<void()>& fn) const {
    try {
        fn();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("tray", "command threw: {}", e.what());
    } catch (...) {
        ST_LOG_ERROR("tray", "command threw");
    }
}

void Tray::setTooltip(const std::wstring& tip) {
    if (tip == tip_) return;
    tip_ = tip;
    if (impl_->item) impl_->item->setTooltip(toUtf8(tip));
}

void Tray::balloon(const std::wstring& title, const std::wstring& text, bool error) {
    GApplication* app = g_application_get_default();
    if (!app || !g_application_get_is_registered(app)) {
        ST_LOG_INFO("tray", "notification not shown (no application): {}", toUtf8(title));
        return;
    }
    const std::string t = toUtf8(title), body = toUtf8(text);
    GNotification* n = g_notification_new(t.c_str());
    if (!body.empty()) g_notification_set_body(n, body.c_str());
    g_notification_set_priority(n, error ? G_NOTIFICATION_PRIORITY_HIGH : G_NOTIFICATION_PRIORITY_NORMAL);
    // A click brings the app back (App answers "show-window" like a second launch).
    g_notification_set_default_action(n, "app.show-window");
    g_application_send_notification(app, "toast", n);   // replaces the previous one
    g_object_unref(n);
}

void Tray::setDarkMenus(bool) {}   // the desktop draws the menu in its own theme

void Tray::setAccent(uint32_t rgb) {
    if (rgb == accent_) return;
    accent_ = rgb;
    if (impl_->item) impl_->item->setAccent(rgb);
}

} // namespace st::app
