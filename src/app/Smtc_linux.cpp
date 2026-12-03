// Smtc on Linux: an MPRIS 2.2 player on the session bus (org.mpris.MediaPlayer2 + org.mpris.MediaPlayer2.Player at
// /org/mpris/MediaPlayer2, GDBus). GNOME Shell shows it in the top bar's media card and on the lock screen,
// gsd-media-keys sends the media keys to it, KDE / Cinnamon / waybar / playerctl see it too.
//
// The bus name is org.mpris.MediaPlayer2.ShadeTube; when it is taken (a sandboxed second ShadeTube: --preview), the
// spec's per-instance name org.mpris.MediaPlayer2.ShadeTube.instance<pid>. Method calls and property writes arrive on
// the GLib main context of the UI thread; they are handed to the callbacks with Dispatcher::post (outside the D-Bus
// handler, guarded by a Lifetime). Property changes are batched into one PropertiesChanged per main-loop turn.
//
// The cover: desktops load mpris:artUrl themselves, and GNOME Shell only reads local files reliably (an https URL needs
// gvfs and goes around the app's proxy), so the cover (~500 px) is fetched through the app's own HTTP stack and kept in
// <cache>/mpris (the current and the previous one); the metadata gets its file:// URL once it is there.
#include "app/Smtc.h"

#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <gio/gio.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <unistd.h>
#include <utility>

namespace st::app {

namespace {

constexpr const char* kTag = "mpris";
constexpr const char* kObjectPath = "/org/mpris/MediaPlayer2";
constexpr const char* kRootIface = "org.mpris.MediaPlayer2";
constexpr const char* kPlayerIface = "org.mpris.MediaPlayer2.Player";
constexpr const char* kBusName = "org.mpris.MediaPlayer2.ShadeTube";
constexpr const char* kNoTrack = "/org/mpris/MediaPlayer2/TrackList/NoTrack";
// The installed desktop file (packaging uses the same id as the GtkApplication): GNOME takes the app's name and icon
// from it.
constexpr const char* kDesktopEntry = "io.github.shadesofdeath.ShadeTube";

constexpr const char* kIntrospection = R"XML(<node>
  <interface name="org.mpris.MediaPlayer2">
    <method name="Raise"/>
    <method name="Quit"/>
    <property name="CanQuit" type="b" access="read"/>
    <property name="CanRaise" type="b" access="read"/>
    <property name="HasTrackList" type="b" access="read"/>
    <property name="Identity" type="s" access="read"/>
    <property name="DesktopEntry" type="s" access="read"/>
    <property name="SupportedUriSchemes" type="as" access="read"/>
    <property name="SupportedMimeTypes" type="as" access="read"/>
  </interface>
  <interface name="org.mpris.MediaPlayer2.Player">
    <method name="Next"/>
    <method name="Previous"/>
    <method name="Pause"/>
    <method name="PlayPause"/>
    <method name="Stop"/>
    <method name="Play"/>
    <method name="Seek"><arg direction="in" name="Offset" type="x"/></method>
    <method name="SetPosition"><arg direction="in" name="TrackId" type="o"/><arg direction="in" name="Position" type="x"/></method>
    <method name="OpenUri"><arg direction="in" name="Uri" type="s"/></method>
    <signal name="Seeked"><arg name="Position" type="x"/></signal>
    <property name="PlaybackStatus" type="s" access="read"/>
    <property name="LoopStatus" type="s" access="readwrite"/>
    <property name="Rate" type="d" access="readwrite"/>
    <property name="Shuffle" type="b" access="readwrite"/>
    <property name="Metadata" type="a{sv}" access="read"/>
    <property name="Volume" type="d" access="readwrite"/>
    <property name="Position" type="x" access="read"/>
    <property name="MinimumRate" type="d" access="read"/>
    <property name="MaximumRate" type="d" access="read"/>
    <property name="CanGoNext" type="b" access="read"/>
    <property name="CanGoPrevious" type="b" access="read"/>
    <property name="CanPlay" type="b" access="read"/>
    <property name="CanPause" type="b" access="read"/>
    <property name="CanSeek" type="b" access="read"/>
    <property name="CanControl" type="b" access="read"/>
  </interface>
</node>)XML";

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string coverUrl(const catalog::Track& t) {
    const auto* img = catalog::pickImage(t.album.images, 480);
    if (!img) return {};
    const std::string& u = img->url;
    if (u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0 || u.rfind("file://", 0) == 0) return u;
    return {};
}

// A local cover (the local library's file:// URL of a folder image or an extracted one): the shell reads the file
// itself, nothing to fetch. "" when it isn't a file:// URL or the file isn't there (then no artUrl).
std::string localCoverUri(const std::string& cover) {
    if (cover.rfind("file://", 0) != 0) return {};
    gchar* path = g_filename_from_uri(cover.c_str(), nullptr, nullptr);
    if (!path) return {};
    std::string uri;
    if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
        if (gchar* u = g_filename_to_uri(path, nullptr, nullptr)) {
            uri = u;
            g_free(u);
        }
    g_free(path);
    return uri;
}

// FNV-1a: a stable, path-safe name for a track id or a cover URL.
std::string hashHex(std::string_view s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return std::format("{:016x}", h);
}

const char* loopName(Smtc::Loop l) {
    switch (l) {
    case Smtc::Loop::Track: return "Track";
    case Smtc::Loop::Playlist: return "Playlist";
    case Smtc::Loop::None: break;
    }
    return "None";
}

// Valid UTF-8 for a GVariant string (g_variant_new_string asserts on invalid input).
std::string validUtf8(const std::string& s) {
    if (g_utf8_validate(s.data(), static_cast<gssize>(s.size()), nullptr)) return s;
    gchar* fixed = g_utf8_make_valid(s.data(), static_cast<gssize>(s.size()));
    std::string out = fixed ? fixed : "";
    g_free(fixed);
    return out;
}

GVariant* stringArray(const std::vector<std::string>& items) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    for (const auto& s : items) g_variant_builder_add(&b, "s", validUtf8(s).c_str());
    return g_variant_builder_end(&b);
}

} // namespace

struct Smtc::Impl {
    Smtc* owner = nullptr;
    GDBusConnection* bus = nullptr;
    GDBusNodeInfo* node = nullptr;
    guint rootId = 0, playerId = 0;
    guint ownerId = 0;
    std::string busName;
    bool triedInstanceName = false;
    guint flushSource = 0;
    guint switchSource = 0;          // moving to the per-instance bus name
    std::set<std::string> changed;   // Player properties waiting for the next PropertiesChanged
    Lifetime life;                   // posted callbacks + cover downloads

    // What the desktop sees.
    bool enabled = false;            // a track is set (clear() resets)
    std::string trackKey;            // dedup of setTrack
    std::string trackPath = kNoTrack;
    std::string title, album, albumArtist;
    std::vector<std::string> artists;
    int trackNumber = 0;
    std::string artUrl;              // file:// of the cached cover ("" while it loads / none)
    std::string coverFor;            // the cover URL artUrl belongs to
    int playing = -1;
    int64_t position = 0;            // ms at positionAt (steady clock)
    int64_t positionAt = 0;
    int64_t duration = 0;            // ms; 0 = unknown (no seeking)
    bool canPrevious = true, canNext = true;
    double volume = 1.0;
    bool shuffle = false;
    Smtc::Loop loop = Smtc::Loop::None;

    ~Impl() {
        if (flushSource) g_source_remove(flushSource);
        if (switchSource) g_source_remove(switchSource);
        if (ownerId) g_bus_unown_name(ownerId);
        if (bus) {
            if (rootId) g_dbus_connection_unregister_object(bus, rootId);
            if (playerId) g_dbus_connection_unregister_object(bus, playerId);
            g_dbus_connection_flush_sync(bus, nullptr, nullptr);
            g_object_unref(bus);
        }
        if (node) g_dbus_node_info_unref(node);
    }

    int64_t currentPosition() const {
        int64_t p = position;
        if (playing == 1) p += nowMs() - positionAt;
        if (duration > 0) p = std::min(p, duration);
        return std::max<int64_t>(0, p);
    }

    // ---- properties -------------------------------------------------------------------------------------------
    GVariant* metadata() const {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "mpris:trackid", g_variant_new_object_path(trackPath.c_str()));
        if (enabled) {
            if (duration > 0) g_variant_builder_add(&b, "{sv}", "mpris:length", g_variant_new_int64(duration * 1000));
            if (!artUrl.empty()) g_variant_builder_add(&b, "{sv}", "mpris:artUrl", g_variant_new_string(artUrl.c_str()));
            g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string(validUtf8(title).c_str()));
            if (!artists.empty()) g_variant_builder_add(&b, "{sv}", "xesam:artist", stringArray(artists));
            if (!album.empty()) g_variant_builder_add(&b, "{sv}", "xesam:album", g_variant_new_string(validUtf8(album).c_str()));
            if (!albumArtist.empty()) g_variant_builder_add(&b, "{sv}", "xesam:albumArtist", stringArray({albumArtist}));
            if (trackNumber > 0) g_variant_builder_add(&b, "{sv}", "xesam:trackNumber", g_variant_new_int32(trackNumber));
        }
        return g_variant_builder_end(&b);
    }

    const char* playbackStatus() const {
        if (!enabled) return "Stopped";
        return playing == 1 ? "Playing" : "Paused";
    }

    GVariant* rootProperty(std::string_view name) const {
        if (name == "CanQuit") return g_variant_new_boolean(TRUE);
        if (name == "CanRaise") return g_variant_new_boolean(TRUE);
        if (name == "HasTrackList") return g_variant_new_boolean(FALSE);
        if (name == "Identity") return g_variant_new_string("ShadeTube");
        if (name == "DesktopEntry") return g_variant_new_string(kDesktopEntry);
        if (name == "SupportedUriSchemes") return stringArray({"shadetube", "spotify"});
        if (name == "SupportedMimeTypes") return stringArray({});
        return nullptr;
    }

    GVariant* playerProperty(std::string_view name) const {
        if (name == "PlaybackStatus") return g_variant_new_string(playbackStatus());
        if (name == "LoopStatus") return g_variant_new_string(loopName(loop));
        if (name == "Rate" || name == "MinimumRate" || name == "MaximumRate") return g_variant_new_double(1.0);
        if (name == "Shuffle") return g_variant_new_boolean(shuffle);
        if (name == "Metadata") return metadata();
        if (name == "Volume") return g_variant_new_double(volume);
        if (name == "Position") return g_variant_new_int64(currentPosition() * 1000);
        if (name == "CanGoNext") return g_variant_new_boolean(enabled && canNext);
        if (name == "CanGoPrevious") return g_variant_new_boolean(enabled && canPrevious);
        if (name == "CanPlay" || name == "CanPause") return g_variant_new_boolean(enabled);
        if (name == "CanSeek") return g_variant_new_boolean(enabled && duration > 0);
        if (name == "CanControl") return g_variant_new_boolean(TRUE);
        return nullptr;
    }

    // ---- change signals ---------------------------------------------------------------------------------------
    void markChanged(std::initializer_list<const char*> names) {
        if (!bus) return;
        for (const char* n : names) changed.insert(n);
        if (!flushSource)
            flushSource = g_idle_add_full(
                G_PRIORITY_DEFAULT,
                [](gpointer p) -> gboolean {
                    auto* self = static_cast<Impl*>(p);
                    self->flushSource = 0;
                    self->flush();
                    return G_SOURCE_REMOVE;
                },
                this, nullptr);
    }

    void flush() {
        if (!bus || changed.empty()) return;
        GVariantBuilder props;
        g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
        for (const auto& n : changed)
            if (GVariant* v = playerProperty(n)) g_variant_builder_add(&props, "{sv}", n.c_str(), v);
        changed.clear();
        GError* err = nullptr;
        g_dbus_connection_emit_signal(bus, nullptr, kObjectPath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                      g_variant_new("(sa{sv}as)", kPlayerIface, &props, nullptr), &err);
        if (err) {
            ST_LOG_WARN(kTag, "PropertiesChanged failed: {}", err->message);
            g_error_free(err);
        }
    }

    void emitSeeked() {
        if (!bus) return;
        g_dbus_connection_emit_signal(bus, nullptr, kObjectPath, kPlayerIface, "Seeked",
                                      g_variant_new("(x)", static_cast<gint64>(currentPosition() * 1000)), nullptr);
    }

    // ---- calls from the desktop (UI thread, inside the D-Bus dispatch) -----------------------------------------
    template <class F>
    void post(F&& fn) {
        Dispatcher::post([guard = life.ref(), self = this, fn = std::forward<F>(fn)]() mutable {
            if (guard.expired()) return;
            try {
                fn(*self->owner);
            } catch (const std::exception& e) {
                ST_LOG_ERROR(kTag, "callback threw: {}", e.what());
            } catch (...) {
                ST_LOG_ERROR(kTag, "callback threw");
            }
        });
    }

    void button(Smtc::Button b) {
        post([b](Smtc& s) {
            if (s.onButton) s.onButton(b);
        });
    }

    void seekTo(int64_t ms) {
        if (!enabled || duration <= 0) return;
        ms = std::clamp<int64_t>(ms, 0, duration);
        post([ms](Smtc& s) {
            if (s.onSeek) s.onSeek(ms);
        });
    }

    void methodCall(const gchar* iface, const gchar* method, GVariant* params, GDBusMethodInvocation* inv) {
        const std::string_view m = method;
        if (std::string_view(iface) == kRootIface) {
            if (m == "Raise") {
                post([](Smtc& s) {
                    if (s.onRaise) s.onRaise();
                });
            } else if (m == "Quit") {
                post([](Smtc& s) {
                    if (s.onQuit) s.onQuit();
                });
            }
            g_dbus_method_invocation_return_value(inv, nullptr);
            return;
        }
        if (m == "Next") {
            if (enabled && canNext) button(Smtc::Button::Next);
        } else if (m == "Previous") {
            if (enabled && canPrevious) button(Smtc::Button::Previous);
        } else if (m == "Pause") {
            if (enabled) button(Smtc::Button::Pause);
        } else if (m == "Play") {
            if (enabled) button(Smtc::Button::Play);
        } else if (m == "PlayPause") {
            if (enabled) button(playing == 1 ? Smtc::Button::Pause : Smtc::Button::Play);
        } else if (m == "Stop") {
            if (enabled) button(Smtc::Button::Stop);
        } else if (m == "Seek") {
            gint64 offsetUs = 0;
            g_variant_get(params, "(x)", &offsetUs);
            if (enabled && duration > 0) {
                const int64_t target = currentPosition() + offsetUs / 1000;
                // The spec: seeking past the end acts like Next; before the start goes to 0.
                if (target >= duration) {
                    if (canNext) button(Smtc::Button::Next);
                } else {
                    seekTo(std::max<int64_t>(0, target));
                }
            }
        } else if (m == "SetPosition") {
            const gchar* track = nullptr;
            gint64 posUs = 0;
            g_variant_get(params, "(&ox)", &track, &posUs);
            // Ignored when the track changed meanwhile, or out of range (the spec).
            if (track && trackPath == track && posUs >= 0 && posUs / 1000 <= duration) seekTo(posUs / 1000);
        } else if (m == "OpenUri") {
            const gchar* uri = nullptr;
            g_variant_get(params, "(&s)", &uri);
            std::string u = uri ? uri : "";
            post([u](Smtc& s) {
                if (s.onOpenUri) s.onOpenUri(u);
            });
        } else {
            g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "unknown method");
            return;
        }
        g_dbus_method_invocation_return_value(inv, nullptr);
    }

    bool setProperty(const gchar* iface, const gchar* name, GVariant* value, GError** error) {
        const std::string_view n = name;
        if (std::string_view(iface) != kPlayerIface) {
            g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY, "read-only property");
            return false;
        }
        if (n == "Volume") {
            const double v = std::clamp(g_variant_get_double(value), 0.0, 1.0);
            if (std::isnan(v)) return true;
            post([v](Smtc& s) {
                if (s.onVolume) s.onVolume(v);
            });
            return true;
        }
        if (n == "Shuffle") {
            const bool on = g_variant_get_boolean(value);
            post([on](Smtc& s) {
                if (s.onShuffle) s.onShuffle(on);
            });
            return true;
        }
        if (n == "LoopStatus") {
            const std::string_view v = g_variant_get_string(value, nullptr);
            Smtc::Loop l = Smtc::Loop::None;
            if (v == "Track") l = Smtc::Loop::Track;
            else if (v == "Playlist") l = Smtc::Loop::Playlist;
            else if (v != "None") {
                g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "LoopStatus: None, Track or Playlist");
                return false;
            }
            post([l](Smtc& s) {
                if (s.onLoop) s.onLoop(l);
            });
            return true;
        }
        if (n == "Rate") return true;   // fixed 1.0 (MinimumRate = MaximumRate): accepted and ignored
        g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY, "read-only property");
        return false;
    }

    // ---- GDBus vtable ---------------------------------------------------------------------------------------------
    static void onMethodCall(GDBusConnection*, const gchar*, const gchar*, const gchar* iface, const gchar* method,
                             GVariant* params, GDBusMethodInvocation* inv, gpointer p) {
        static_cast<Impl*>(p)->methodCall(iface, method, params, inv);
    }
    static GVariant* onGetProperty(GDBusConnection*, const gchar*, const gchar*, const gchar* iface, const gchar* name,
                                   GError** error, gpointer p) {
        const auto* self = static_cast<const Impl*>(p);
        GVariant* v = std::string_view(iface) == kRootIface ? self->rootProperty(name) : self->playerProperty(name);
        if (!v) g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property %s", name);
        return v;
    }
    static gboolean onSetProperty(GDBusConnection*, const gchar*, const gchar*, const gchar* iface, const gchar* name,
                                  GVariant* value, GError** error, gpointer p) {
        return static_cast<Impl*>(p)->setProperty(iface, name, value, error) ? TRUE : FALSE;
    }

    // ---- the bus name -------------------------------------------------------------------------------------------
    void own(const std::string& name) {
        busName = name;
        ownerId = g_bus_own_name_on_connection(
            bus, name.c_str(), G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
            [](GDBusConnection*, const gchar* n, gpointer) { ST_LOG_INFO(kTag, "media controls ready ({})", n); },
            [](GDBusConnection* c, const gchar* n, gpointer p) {
                auto* self = static_cast<Impl*>(p);
                if (c && !self->triedInstanceName) {
                    // Another ShadeTube has the name: the spec's per-instance one (outside this callback).
                    self->triedInstanceName = true;
                    self->switchSource = g_idle_add(
                        [](gpointer q) -> gboolean {
                            auto* me = static_cast<Impl*>(q);
                            me->switchSource = 0;
                            if (me->ownerId) g_bus_unown_name(me->ownerId);
                            me->ownerId = 0;
                            me->own(std::format("{}.instance{}", kBusName, static_cast<long>(getpid())));
                            return G_SOURCE_REMOVE;
                        },
                        self);
                    return;
                }
                ST_LOG_WARN(kTag, "bus name {} not available: no media controls", n ? n : "?");
            },
            this, nullptr);
    }
};

Smtc::Smtc() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }

Smtc::~Smtc() = default;

bool Smtc::ready() const { return impl_ && impl_->bus && impl_->rootId && impl_->playerId; }

bool Smtc::init(void*) {
    if (ready()) return true;
    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!bus) {
        ST_LOG_WARN(kTag, "no session bus: {}", err ? err->message : "?");
        if (err) g_error_free(err);
        return false;
    }
    GDBusNodeInfo* node = g_dbus_node_info_new_for_xml(kIntrospection, &err);
    if (!node) {
        ST_LOG_ERROR(kTag, "introspection: {}", err ? err->message : "?");
        if (err) g_error_free(err);
        g_object_unref(bus);
        return false;
    }
    static const GDBusInterfaceVTable vtable = {&Impl::onMethodCall, &Impl::onGetProperty, &Impl::onSetProperty, {nullptr}};
    auto& d = *impl_;
    d.bus = bus;
    d.node = node;
    d.rootId = g_dbus_connection_register_object(bus, kObjectPath, g_dbus_node_info_lookup_interface(node, kRootIface),
                                                 &vtable, &d, nullptr, &err);
    if (d.rootId)
        d.playerId = g_dbus_connection_register_object(bus, kObjectPath, g_dbus_node_info_lookup_interface(node, kPlayerIface),
                                                       &vtable, &d, nullptr, &err);
    if (!d.rootId || !d.playerId) {
        ST_LOG_WARN(kTag, "registering the player failed: {}", err ? err->message : "?");
        if (err) g_error_free(err);
        if (d.rootId) g_dbus_connection_unregister_object(bus, d.rootId);
        d.rootId = d.playerId = 0;
        d.bus = nullptr;
        d.node = nullptr;
        g_dbus_node_info_unref(node);
        g_object_unref(bus);
        return false;
    }
    d.own(kBusName);
    return true;
}

void Smtc::setTrack(const catalog::Track& t) {
    if (!ready()) return;
    auto& d = *impl_;
    const std::string cover = coverUrl(t);
    const std::string artists = t.artistLine();
    std::string key = t.id + '\x1f' + t.name + '\x1f' + artists + '\x1f' + t.album.name + '\x1f' + cover;
    if (d.enabled && key == d.trackKey) return;
    // A valid object path per song (the spec: unique within the "track list"; ours has none).
    std::string path = "/org/mpris/MediaPlayer2/Track/t" + hashHex(t.id.empty() ? t.name : t.id);
    const bool newTrack = !d.enabled || d.trackPath != path;
    d.enabled = true;
    d.trackKey = std::move(key);
    d.trackPath = std::move(path);
    d.title = t.name;
    d.album = t.album.name;
    d.artists.clear();
    for (const auto& a : t.artists)
        if (!a.name.empty()) d.artists.push_back(a.name);
    if (d.artists.empty() && !artists.empty()) d.artists.push_back(artists);
    d.albumArtist = !t.artists.empty() ? t.artists.front().name : std::string{};
    d.trackNumber = t.trackNumber;
    if (newTrack) {
        d.position = 0;
        d.positionAt = nowMs();
        d.duration = t.durationMs > 0 ? t.durationMs : 0;
    }
    if (cover != d.coverFor) {
        d.artUrl.clear();
        d.coverFor = cover;
    }
    if (d.artUrl.empty() && cover.rfind("file://", 0) == 0) d.artUrl = localCoverUri(cover);
    d.markChanged({"Metadata", "PlaybackStatus", "CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek"});
    if (cover.empty() || !d.artUrl.empty() || cover.rfind("file://", 0) == 0) return;

    // The cover to a local file (see the top): <cache>/mpris/<hash>.img, reused while it is there.
    const std::filesystem::path dir = paths::cacheDir() / "mpris";
    const std::filesystem::path file = dir / (hashHex(cover) + ".img");
    std::error_code ec;
    if (std::filesystem::exists(file, ec) && std::filesystem::file_size(file, ec) > 0) {
        gchar* uri = g_filename_to_uri(file.c_str(), nullptr, nullptr);
        if (uri) {
            d.artUrl = uri;
            g_free(uri);
            d.markChanged({"Metadata"});
            return;
        }
    }
    async(
        Priority::Low, d.life.ref(),
        [cover, dir, file] {
            http::Limits limits;
            limits.maxBytes = 4 * 1024 * 1024;
            limits.timeout = std::chrono::seconds(20);
            limits.accept = [](std::string_view type) { return type.starts_with("image/"); };
            auto r = http::getLimited(cover, limits);
            if (r.statusCode < 200 || r.statusCode >= 300 || r.body.empty()) throw std::runtime_error(std::format("HTTP {}", r.statusCode));
            std::error_code ec2;
            std::filesystem::create_directories(dir, ec2);
            // Only the newest few covers stay (the one on screen and the one before it are what the shell may read).
            std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> old;
            for (const auto& e : std::filesystem::directory_iterator(dir, ec2))
                if (e.is_regular_file(ec2)) old.emplace_back(e.last_write_time(ec2), e.path());
            std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (size_t i = 3; i < old.size(); ++i) std::filesystem::remove(old[i].second, ec2);
            const std::filesystem::path tmp = file.string() + ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
                if (!out) throw std::runtime_error("cover not written");
            }
            std::filesystem::rename(tmp, file);
            return file;
        },
        [this, cover](Result<std::filesystem::path> r) {
            if (!ready()) return;
            if (!r) {
                ST_LOG_DEBUG(kTag, "cover not cached: {}", r.errorMessage());
                return;
            }
            if (impl_->coverFor != cover) return;   // another track by now
            gchar* uri = g_filename_to_uri(r->c_str(), nullptr, nullptr);
            if (!uri) return;
            impl_->artUrl = uri;
            g_free(uri);
            impl_->markChanged({"Metadata"});
        });
}

void Smtc::setPlaying(bool playing) {
    if (!ready()) return;
    auto& d = *impl_;
    if (d.playing == static_cast<int>(playing)) return;
    d.position = d.currentPosition();   // the clock stops / starts here
    d.positionAt = nowMs();
    d.playing = playing ? 1 : 0;
    d.markChanged({"PlaybackStatus"});
}

void Smtc::setTimeline(int64_t positionMs, int64_t durationMs) {
    if (!ready()) return;
    auto& d = *impl_;
    if (durationMs <= 0) durationMs = positionMs = 0;
    positionMs = std::clamp<int64_t>(positionMs, 0, durationMs);
    const int64_t expected = d.currentPosition();
    const bool jumped = std::abs(positionMs - expected) > 1500;
    if (durationMs != d.duration) {
        d.duration = durationMs;
        d.markChanged({"Metadata", "CanSeek"});
    }
    d.position = positionMs;
    d.positionAt = nowMs();
    // A seek (ours or the desktop's): clients extrapolate the position themselves and only re-read it on Seeked.
    if (jumped && d.enabled) d.emitSeeked();
}

void Smtc::setNavigation(bool canPrevious, bool canNext) {
    if (!ready()) return;
    auto& d = *impl_;
    if (d.canPrevious == canPrevious && d.canNext == canNext) return;
    d.canPrevious = canPrevious;
    d.canNext = canNext;
    d.markChanged({"CanGoNext", "CanGoPrevious"});
}

void Smtc::clear() {
    if (!ready()) return;
    auto& d = *impl_;
    if (!d.enabled) return;
    d.enabled = false;
    d.trackKey.clear();
    d.trackPath = kNoTrack;
    d.title.clear();
    d.album.clear();
    d.albumArtist.clear();
    d.artists.clear();
    d.trackNumber = 0;
    d.artUrl.clear();
    d.coverFor.clear();
    d.playing = -1;
    d.position = d.duration = 0;
    d.markChanged({"Metadata", "PlaybackStatus", "CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek"});
}

void Smtc::setVolume(double volume) {
    if (!ready() || std::isnan(volume)) return;
    volume = std::clamp(volume, 0.0, 1.0);
    if (std::abs(volume - impl_->volume) < 0.0005) return;
    impl_->volume = volume;
    impl_->markChanged({"Volume"});
}

void Smtc::setShuffle(bool on) {
    if (!ready() || impl_->shuffle == on) return;
    impl_->shuffle = on;
    impl_->markChanged({"Shuffle"});
}

void Smtc::setLoop(Loop loop) {
    if (!ready() || impl_->loop == loop) return;
    impl_->loop = loop;
    impl_->markChanged({"LoopStatus"});
}

} // namespace st::app
