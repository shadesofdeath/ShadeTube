// Song-change notification, the Linux app part (see app/SongNotification.h; the Windows one is SongNotifier.cpp): the
// player hook, whether a ShadeTube window is in view, the cover file and a GNotification with "Sonraki" / "Beğen".
//
// The notification goes through the GtkApplication (GNOME's org.gtk.Notifications, the notification portal in a
// Flatpak, org.freedesktop.Notifications elsewhere), id "song": a new song replaces it, and it is withdrawn when the
// song would have ended and at exit. Its buttons are the app actions "app.song-next" / "app.song-like" (the song's key
// as the target: a stale notification never skips or likes another song), its body "app.show-window" (main_linux.cpp).
//
// In view: one of our windows has the focus, or the mini player is shown (a Wayland app can't tell whether another
// window covers it). Busy: left to the desktop (GNOME's Do Not Disturb holds the banner back itself).
//
// macOS: the same, shown through UserNotifications (app/MacNotify; GNotification needs the registered application,
// never there): only from ShadeTube.app, after macOS's permission prompt. Focus is left to macOS too. A media key's
// change notifies too (no system overlay shows the song there).
#include "app/SongNotification.h"

#include "app/AppContext.h"
#include "app/Commands.h"
#include "app/InternetRadio.h"
#include "app/SettingsWidgets.h"
#include "app/Together.h"
#include "catalog/TrackKind.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"

#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
#include "app/Instance.h"
#include "app/MacHelpers.h"
#include "app/MacNotify.h"
#elif defined(__APPLE__)
#include "app/Instance.h"
#include "app/MacNotify.h"
#include <gtk/gtk.h>
#else
#include <gtk/gtk.h>
#endif

#include <algorithm>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>

namespace st::app {

namespace songnotify {
namespace {

namespace fs = std::filesystem;
constexpr const char* kTag = "songnotify";
constexpr const char* kId = "song";

struct State {
    std::string pendingId;
    double pendingAt = 0;
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    uint64_t timer = 0;
    uint64_t expiry = 0;                 // withdraws the notification when the song would have ended
#else
    guint timer = 0;
    guint expiry = 0;                 // withdraws the notification when the song would have ended
#endif
    std::deque<double> changes;
    double mediaControlAt = -1e12;
    std::string lastJudged;
    int imageSlot = 0;
    Lifetime life;
    std::optional<catalog::Track> shown;   // the song of the notification on screen (its buttons' target)
    bool actions = false;
};
State& state() {
    static State s;
    return s;
}

std::string keyOf(const catalog::Track& t) { return t.id.empty() ? "name:" + t.name : t.id; }

bool appInView() {
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    return mac::appInView();
#else
    GListModel* list = gtk_window_get_toplevels();
    const guint n = list ? g_list_model_get_n_items(list) : 0;
    bool inView = false;
    for (guint i = 0; i < n && !inView; ++i) {
        auto* w = GTK_WINDOW(g_list_model_get_item(list, i));
        if (gtk_window_is_active(w)) {
            inView = true;
        } else if (gtk_widget_get_visible(GTK_WIDGET(w))) {
            // The mini player on screen already shows the song.
            const char* title = gtk_window_get_title(w);
            GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(w));
            const bool minimized = surf && GDK_IS_TOPLEVEL(surf) &&
                                   (gdk_toplevel_get_state(GDK_TOPLEVEL(surf)) & GDK_TOPLEVEL_STATE_MINIMIZED);
            if (title && std::string_view(title) == "ShadeTube Mini" && !minimized) inView = true;
        }
        g_object_unref(w);
    }
    return inView;
#endif
}

void withdraw() {
    auto& s = state();
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    if (s.expiry) Dispatcher::cancelDelayed(s.expiry);
#else
    if (s.expiry) g_source_remove(s.expiry);
#endif
    s.expiry = 0;
    if (s.shown) {
#ifdef __APPLE__
        macnotify::withdraw(kId);
#else
        if (GApplication* app = g_application_get_default()) g_application_withdraw_notification(app, kId);
#endif
    }
    s.shown.reset();
}

void onAction(const std::string& action, const std::string& key) {
    auto& s = state();
    auto* p = ctx().player;
    if (!s.shown || keyOf(*s.shown) != key) {
        ST_LOG_INFO(kTag, "\"{}\" from the notification of a song that is no longer shown: ignored", action);
        return;
    }
    const catalog::Track t = *s.shown;
    if (action == "next") {
        const auto* cur = p ? p->current() : nullptr;
        if (cur && keyOf(*cur) == key) p->next();
        else ST_LOG_INFO(kTag, "\"next\" from the notification of a song that is no longer playing: ignored");
    } else if (action == "like") {
        auto& lib = ctx().library;
        if (lib.canLike(t.id) && !lib.isLiked(t.id)) lib.setLiked(t, true);
    }
}

void ensureActions() {
    auto& s = state();
#ifdef __APPLE__
    if (s.actions) return;
    s.actions = true;
    macnotify::setHandler([](const std::string& action, const std::string& key) {
        if (action.empty()) instance::deliverActivate();   // the body: as "app.show-window"
        else onAction(action, key);
    });
#else
    GApplication* app = g_application_get_default();
    if (s.actions || !app) return;
    s.actions = true;
    for (const char* name : {"song-next", "song-like"}) {
        GSimpleAction* a = g_simple_action_new(name, G_VARIANT_TYPE_STRING);
        g_signal_connect(a, "activate", G_CALLBACK(+[](GSimpleAction* act, GVariant* param, gpointer) {
                             const std::string which = std::string_view(g_action_get_name(G_ACTION(act))) == "song-next" ? "next" : "like";
                             std::string key = param ? g_variant_get_string(param, nullptr) : "";
                             Dispatcher::post([which, key] { onAction(which, key); });
                         }),
                         nullptr);
        g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(a));
        g_object_unref(a);
    }
#endif
}

void present(const catalog::Track& t, const fs::path& image) {
    auto& s = state();
    const auto* cur = ctx().player ? ctx().player->current() : nullptr;
    if (!cur || keyOf(*cur) != keyOf(t)) return;
#ifdef __APPLE__
    if (!macnotify::available()) {
        ST_LOG_INFO(kTag, "no app bundle to notify through (run ShadeTube.app)");
        return;
    }
#else
    GApplication* app = g_application_get_default();
    if (!app || !g_application_get_is_registered(app)) {
        ST_LOG_INFO(kTag, "no application to notify through");
        return;
    }
#endif
    ensureActions();
    auto& lib = ctx().library;
    const bool likeButton = lib.canLike(t.id) && !lib.isLiked(t.id);
    std::string body = t.artistLine();
    if (!t.album.name.empty()) body += (body.empty() ? "" : " · ") + t.album.name;
    const std::string key = keyOf(t);
#ifdef __APPLE__
    std::vector<macnotify::Button> buttons{{"next", toUtf8(tr(L"Sonraki"))}};
    if (likeButton) buttons.push_back({"like", toUtf8(tr(L"Beğen"))});
    macnotify::show(kId, t.name, body, image, buttons, key);
#else
    GNotification* n = g_notification_new(t.name.c_str());
    if (!body.empty()) g_notification_set_body(n, body.c_str());
    if (!image.empty()) {
        GFile* f = g_file_new_for_path(image.c_str());
        GIcon* icon = g_file_icon_new(f);
        g_notification_set_icon(n, icon);
        g_object_unref(icon);
        g_object_unref(f);
    }
    g_notification_set_priority(n, G_NOTIFICATION_PRIORITY_LOW);
    g_notification_set_default_action(n, "app.show-window");
    g_notification_add_button_with_target_value(n, toUtf8(tr(L"Sonraki")).c_str(), "app.song-next", g_variant_new_string(key.c_str()));
    if (likeButton)
        g_notification_add_button_with_target_value(n, toUtf8(tr(L"Beğen")).c_str(), "app.song-like", g_variant_new_string(key.c_str()));
    g_application_send_notification(app, kId, n);
    g_object_unref(n);
#endif
    s.shown = t;
    // Gone when the song would have ended (at least a minute, at most 15).
    const int64_t duration = ctx().player->durationMs() > 0 ? ctx().player->durationMs() : t.durationMs;
    const int64_t left = std::clamp<int64_t>((duration - ctx().player->positionMs()) / 1000, 60, 900);
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    if (s.expiry) Dispatcher::cancelDelayed(s.expiry);
    s.expiry = Dispatcher::postDelayed(std::chrono::seconds(left), [] {
        state().expiry = 0;
        withdraw();
    });
#else
    if (s.expiry) g_source_remove(s.expiry);
    s.expiry = g_timeout_add_seconds(static_cast<guint>(left), [](gpointer) -> gboolean {
        state().expiry = 0;
        withdraw();
        return G_SOURCE_REMOVE;
    }, nullptr);
#endif
    ST_LOG_INFO(kTag, "notified{}{}", image.empty() ? "" : " with the cover", likeButton ? ", like button" : "");
}

// The cover as a small file the notification server can read (two files in turn: the one on screen is never rewritten
// under it).
void notify(const catalog::Track& t) {
    auto& s = state();
    const auto* img = catalog::pickImage(t.album.images, 300);
    if (!img || (img->url.rfind("https://", 0) != 0 && img->url.rfind("http://", 0) != 0)) return present(t, {});
    const fs::path file = paths::cacheDir() / "notify" / std::format("now-playing-{}.img", s.imageSlot++ % 2);
    async(
        Priority::High, s.life.ref(),
        [url = img->url, file] {
            http::Limits limits;
            limits.maxBytes = 4 * 1024 * 1024;
            limits.timeout = std::chrono::seconds(15);
            limits.accept = [](std::string_view type) { return type.starts_with("image/"); };
            auto r = http::getLimited(url, limits);
            if (r.statusCode < 200 || r.statusCode >= 300 || r.body.empty()) throw std::runtime_error(std::format("HTTP {}", r.statusCode));
            std::error_code ec;
            fs::create_directories(file.parent_path(), ec);
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            out.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
            if (!out) throw std::runtime_error("cover not written");
            return file;
        },
        [t](Result<fs::path> r) {
            if (!r) ST_LOG_INFO(kTag, "no cover for the notification: {}", r.errorMessage());
            present(t, r ? *r : fs::path{});
        });
}

void fireTimer() {
    auto& s = state();
    s.timer = 0;
    auto* p = ctx().player;
    const auto* cur = p ? p->current() : nullptr;
    if (!cur || keyOf(*cur) != s.pendingId) return;
    const double now = static_cast<double>(steadyMs());
    while (!s.changes.empty() && s.changes.front() < now - kStormWindowMs) s.changes.pop_front();
    Input in;
    in.enabled = Settings::get().songNotifications;
    in.song = !radio::isStationId(cur->id) && !catalog::isPodcastId(cur->id) && !p->isLive();
    const auto st = p->status();
    in.playing = st == player::Status::Playing || st == player::Status::Buffering || st == player::Status::Resolving;
    in.repeat = s.pendingId == s.lastJudged;
    in.inView = appInView();
    in.sinceMediaControlMs = s.pendingAt - s.mediaControlAt;
    in.guest = together::guest();
    in.recentChanges = static_cast<int>(s.changes.size());
    in.busy = false;
    const Verdict v = decide(in);
    s.lastJudged = s.pendingId;
    if (v == Verdict::Off) return;
    ST_LOG_INFO(kTag, "song changed: {}", name(v));
    if (v == Verdict::Show) notify(*cur);
}

#if !(defined(__APPLE__) && defined(ST_NATIVE_MAC))
gboolean onTimer(gpointer) {
    fireTimer();
    return G_SOURCE_REMOVE;
}
#endif

void onTrackChanged(const catalog::Track& t) {
    auto& s = state();
    const double now = static_cast<double>(steadyMs());
    s.changes.push_back(now);
    while (!s.changes.empty() && s.changes.front() < now - kStormWindowMs) s.changes.pop_front();
    if (!Settings::get().songNotifications) return;
    s.pendingId = keyOf(t);
    s.pendingAt = now;
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    if (s.timer) Dispatcher::cancelDelayed(s.timer);
    s.timer = Dispatcher::postDelayed(std::chrono::milliseconds(kDebounceMs), [] { fireTimer(); });
#else
    if (s.timer) g_source_remove(s.timer);
    s.timer = g_timeout_add(kDebounceMs, &onTimer, nullptr);
#endif
}

} // namespace

#ifdef __APPLE__
// macOS shows no overlay for a media key (F7-F9, the headphones' buttons): nothing else shows the new song, so a change
// from them notifies, as ShadeTube's own hotkeys do on Windows.
void noteMediaControl() {}
#else
void noteMediaControl() { state().mediaControlAt = static_cast<double>(steadyMs()); }
#endif

} // namespace songnotify

void initSongNotifications() {
    ctx().trackChangedHooks.push_back([](const catalog::Track& t) { songnotify::onTrackChanged(t); });
    // Exit: the song's notification goes (its buttons would have no one to talk to).
    ctx().persistHooks.push_back([] {
        auto& s = songnotify::state();
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
        if (s.timer) Dispatcher::cancelDelayed(s.timer);
#else
        if (s.timer) g_source_remove(s.timer);
#endif
        s.timer = 0;
        songnotify::withdraw();
    });
}

void buildSongNotificationRow(ui::Column* c, const std::function<void()>&) {
    settingsToggle(c, tr(L"Şarkı değişince bildirim göster"),
                   tr(L"ShadeTube penceresi görünmüyorken yeni bir şarkı başlayınca kapağı, adı ve sanatçısıyla bir "
                      L"masaüstü bildirimi çıkar; Sonraki ve Beğen düğmeleriyle. Mini oynatıcı ekrandayken ve medya "
                      L"tuşlarıyla geçişlerde çıkmaz."),
                   Settings::get().songNotifications, [](bool v) { Settings::get().songNotifications = v; });
}

} // namespace st::app
