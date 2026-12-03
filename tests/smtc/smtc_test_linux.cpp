// smtc_test (Linux) - app/Smtc_linux.cpp, the MPRIS player, against the real session bus.
//
//   smtc_test           exports the player (title / artists / album / cover from a local HTTP server / timeline /
//                       volume / shuffle / repeat), then a client on its own connection and thread reads everything back
//                       the way GNOME Shell does (Introspect, Get / GetAll, PropertiesChanged), calls every Player method
//                       and property setter and checks that the callbacks arrive on the UI thread with the right values;
//                       the cover across track changes (another fetched cover, none, a local file's, a cached one again);
//                       clear() stops it; destroying the object gives the bus name up.
//   smtc_test --hold N  exports a playing track and keeps it there for N seconds (for gdbus / dbus-monitor from outside).
//
// The checks run on a private bus of their own (GTestDBus: a dbus-daemon started for the test), so a ShadeTube that
// runs meanwhile (it owns org.mpris.MediaPlayer2.ShadeTube on the session bus) can't answer in the test player's
// place; without dbus-daemon, and with --hold, the session bus.
// Exit codes: 0 ok, 1 init failed, 3 a check failed. Needs a session bus (DBUS_SESSION_BUS_ADDRESS); plays nothing.
#include "app/Smtc.h"
#include "catalog/Models.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/ThreadPool.h"

#include <gio/gio.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using st::app::Smtc;
using namespace std::chrono_literals;

namespace {

constexpr const char* kBus = "org.mpris.MediaPlayer2.ShadeTube";
constexpr const char* kPath = "/org/mpris/MediaPlayer2";
constexpr const char* kRoot = "org.mpris.MediaPlayer2";
constexpr const char* kPlayer = "org.mpris.MediaPlayer2.Player";
const std::string kTitle = "ShadeTube MPRIS testi · Şarkı";
constexpr int64_t kDurationMs = 240'000;
constexpr int64_t kPositionMs = 30'000;

std::atomic<int> g_failures{0};

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

// Everything the player reported back (UI thread writes, the client thread reads).
struct Received {
    std::atomic<int> play{0}, pause{0}, next{0}, previous{0}, stop{0}, raise{0}, quit{0};
    std::atomic<int64_t> seek{-1};
    std::atomic<int> seeks{0};
    std::atomic<double> volume{-1};
    std::atomic<int> shuffle{-1};
    std::atomic<int> loop{-1};
    std::atomic<int> uris{0};
    std::string uri;   // written before `uris` is bumped
    std::atomic<bool> offUiThread{false};
};

// A one-request-per-connection HTTP server on 127.0.0.1 with a tiny PNG (the cover).
struct CoverServer {
    int ls = -1;
    uint16_t port = 0;
    std::thread th;
    std::atomic<int> served{0};
    bool start() {
        ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(ls, 4) != 0 ||
            getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len) != 0)
            return false;
        port = ntohs(a.sin_port);
        th = std::thread([this] {
            static const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0x0D, 'I', 'H', 'D', 'R'};
            for (;;) {
                const int s = accept(ls, nullptr, nullptr);
                if (s < 0) return;
                char buf[4096];
                (void)recv(s, buf, sizeof buf, 0);
                const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: " + std::to_string(sizeof png) +
                                         "\r\nConnection: close\r\n\r\n";
                (void)send(s, head.data(), head.size(), MSG_NOSIGNAL);
                (void)send(s, png, sizeof png, MSG_NOSIGNAL);
                ++served;
                close(s);
            }
        });
        return true;
    }
    ~CoverServer() {
        if (ls >= 0) shutdown(ls, SHUT_RDWR), close(ls);
        if (th.joinable()) th.join();
    }
};

st::catalog::Track testTrack(uint16_t coverPort) {
    st::catalog::Track t;
    t.id = "8f3471b5-7e6a-48da-86a9-c1c07a0f47ae";
    t.name = kTitle;
    t.artists = {{"", "Pink Floyd"}, {"", "İkinci Sanatçı"}};
    t.album.name = "The Dark Side of the Moon";
    t.album.images = {{"http://127.0.0.1:" + std::to_string(coverPort) + "/cover.png", 500, 500}};
    t.durationMs = static_cast<int>(kDurationMs);
    t.trackNumber = 3;
    return t;
}

// ---- the client (its own connection, thread and main context) ----

struct Client {
    GMainContext* ctx = g_main_context_new();
    GDBusConnection* c = nullptr;
    std::string dest = kBus;

    bool connect() {
        g_main_context_push_thread_default(ctx);
        GError* err = nullptr;
        gchar* addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (addr)
            c = g_dbus_connection_new_for_address_sync(
                addr, static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                nullptr, nullptr, &err);
        g_free(addr);
        if (err) {
            std::printf("  client: %s\n", err->message);
            g_error_free(err);
        }
        return c != nullptr;
    }
    ~Client() {
        if (c) {
            g_dbus_connection_close_sync(c, nullptr, nullptr);
            g_object_unref(c);
        }
        g_main_context_pop_thread_default(ctx);
        g_main_context_unref(ctx);
    }
    void spin(std::chrono::milliseconds d) {
        const auto until = std::chrono::steady_clock::now() + d;
        while (std::chrono::steady_clock::now() < until) {
            while (g_main_context_iteration(ctx, FALSE)) {
            }
            std::this_thread::sleep_for(5ms);
        }
    }
    GVariant* call(const char* bus, const char* path, const char* iface, const char* method, GVariant* args, const char* replyType) {
        GError* err = nullptr;
        GVariant* r = g_dbus_connection_call_sync(c, bus, path, iface, method, args, replyType ? G_VARIANT_TYPE(replyType) : nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
        if (err) {
            std::printf("  %s.%s: %s\n", iface, method, err->message);
            g_error_free(err);
        }
        return r;
    }
    bool hasOwner(const char* name) {
        GVariant* r = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                           g_variant_new("(s)", name), "(b)");
        gboolean b = FALSE;
        if (r) {
            g_variant_get(r, "(b)", &b);
            g_variant_unref(r);
        }
        return b;
    }
    // The property's value (caller unrefs), null on failure.
    GVariant* get(const char* iface, const char* name) {
        GVariant* r = call(dest.c_str(), kPath, "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", iface, name), "(v)");
        if (!r) return nullptr;
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        g_variant_unref(r);
        return v;
    }
    std::string getString(const char* iface, const char* name) {
        GVariant* v = get(iface, name);
        std::string s = v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_get_string(v, nullptr) : "";
        if (v) g_variant_unref(v);
        return s;
    }
    bool set(const char* iface, const char* name, GVariant* value) {
        GVariant* r = call(dest.c_str(), kPath, "org.freedesktop.DBus.Properties", "Set", g_variant_new("(ssv)", iface, name, value), nullptr);
        if (r) g_variant_unref(r);
        return r != nullptr;
    }
    bool player(const char* method, GVariant* args = nullptr) {
        GVariant* r = call(dest.c_str(), kPath, kPlayer, method, args, nullptr);
        if (r) g_variant_unref(r);
        return r != nullptr;
    }
};

// Waits (spinning the client's context) until `cond` or `ms`.
bool waitFor(Client& cl, const std::function<bool()>& cond, int ms = 2000) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!cond()) {
        if (std::chrono::steady_clock::now() > until) return false;
        cl.spin(10ms);
    }
    return true;
}

std::string metaString(GVariant* meta, const char* key) {
    GVariant* v = g_variant_lookup_value(meta, key, nullptr);
    std::string s;
    if (v && (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH)))
        s = g_variant_get_string(v, nullptr);
    if (v) g_variant_unref(v);
    return s;
}

void runClient(Smtc& smtc, Received& rx, CoverServer& cover, std::atomic<bool>& done) {
    Client cl;
    if (!cl.connect()) {
        check(false, "client connection");
        done = true;
        return;
    }
    std::printf("bus:\n");
    check(waitFor(cl, [&] { return cl.hasOwner(kBus); }, 3000), std::string("owns ") + kBus);

    std::printf("introspection:\n");
    {
        GVariant* r = cl.call(kBus, kPath, "org.freedesktop.DBus.Introspectable", "Introspect", nullptr, "(s)");
        const char* xml = nullptr;
        if (r) g_variant_get(r, "(&s)", &xml);
        const std::string s = xml ? xml : "";
        check(s.find("interface name=\"org.mpris.MediaPlayer2\"") != std::string::npos, "org.mpris.MediaPlayer2");
        check(s.find("interface name=\"org.mpris.MediaPlayer2.Player\"") != std::string::npos, "org.mpris.MediaPlayer2.Player");
        if (r) g_variant_unref(r);
    }

    std::printf("root properties:\n");
    check(cl.getString(kRoot, "Identity") == "ShadeTube", "Identity");
    check(cl.getString(kRoot, "DesktopEntry") == "io.github.shadesofdeath.ShadeTube", "DesktopEntry");
    for (const char* b : {"CanQuit", "CanRaise"}) {
        GVariant* v = cl.get(kRoot, b);
        check(v && g_variant_get_boolean(v), b);
        if (v) g_variant_unref(v);
    }

    std::printf("metadata:\n");
    // The cover arrives once it is fetched and cached (a second property change).
    std::string art;
    waitFor(cl, [&] {
        GVariant* m = cl.get(kPlayer, "Metadata");
        if (m) {
            art = metaString(m, "mpris:artUrl");
            g_variant_unref(m);
        }
        return !art.empty();
    }, 5000);
    GVariant* meta = cl.get(kPlayer, "Metadata");
    std::string trackId;
    if (meta) {
        check(metaString(meta, "xesam:title") == kTitle, "xesam:title (UTF-8)");
        check(metaString(meta, "xesam:album") == "The Dark Side of the Moon", "xesam:album");
        GVariant* artists = g_variant_lookup_value(meta, "xesam:artist", G_VARIANT_TYPE_STRING_ARRAY);
        gsize n = 0;
        const gchar** list = artists ? g_variant_get_strv(artists, &n) : nullptr;
        check(n == 2 && std::string(list[0]) == "Pink Floyd" && std::string(list[1]) == "İkinci Sanatçı", "xesam:artist (both)");
        g_free(list);
        if (artists) g_variant_unref(artists);
        int64_t length = 0;
        g_variant_lookup(meta, "mpris:length", "x", &length);
        check(length == kDurationMs * 1000, "mpris:length (us)");
        trackId = metaString(meta, "mpris:trackid");
        check(trackId.rfind("/org/mpris/MediaPlayer2/Track/", 0) == 0, "mpris:trackid " + trackId);
        g_variant_unref(meta);
    } else {
        check(false, "Metadata");
    }
    check(art.rfind("file://", 0) == 0 && cover.served > 0, "mpris:artUrl (cached file) " + art);

    std::printf("player properties:\n");
    check(cl.getString(kPlayer, "PlaybackStatus") == "Playing", "PlaybackStatus Playing");
    {
        GVariant* v = cl.get(kPlayer, "Position");
        const int64_t pos = v ? g_variant_get_int64(v) : -1;
        if (v) g_variant_unref(v);
        check(pos >= kPositionMs * 1000 && pos < (kPositionMs + 5000) * 1000, "Position " + std::to_string(pos));
        v = cl.get(kPlayer, "Volume");
        check(v && std::abs(g_variant_get_double(v) - 0.8) < 1e-9, "Volume 0.8");
        if (v) g_variant_unref(v);
        v = cl.get(kPlayer, "Shuffle");
        check(v && !g_variant_get_boolean(v), "Shuffle false");
        if (v) g_variant_unref(v);
        check(cl.getString(kPlayer, "LoopStatus") == "Playlist", "LoopStatus Playlist");
        for (const char* b : {"CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek", "CanControl"}) {
            v = cl.get(kPlayer, b);
            check(v && g_variant_get_boolean(v), b);
            if (v) g_variant_unref(v);
        }
    }

    std::printf("PropertiesChanged:\n");
    std::atomic<int> pausedSignals{0};
    const guint sub = g_dbus_connection_signal_subscribe(
        cl.c, kBus, "org.freedesktop.DBus.Properties", "PropertiesChanged", kPath, kPlayer, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params, gpointer p) {
            GVariant* changed = nullptr;
            g_variant_get(params, "(&s@a{sv}@as)", nullptr, &changed, nullptr);
            const char* status = nullptr;
            if (changed && g_variant_lookup(changed, "PlaybackStatus", "&s", &status) && std::string(status) == "Paused")
                ++*static_cast<std::atomic<int>*>(p);
            if (changed) g_variant_unref(changed);
        },
        &pausedSignals, nullptr);
    cl.spin(100ms);
    st::Dispatcher::post([&smtc] { smtc.setPlaying(false); });
    check(waitFor(cl, [&] { return pausedSignals > 0; }), "PlaybackStatus -> Paused announced");
    check(cl.getString(kPlayer, "PlaybackStatus") == "Paused", "PlaybackStatus Paused");
    g_dbus_connection_signal_unsubscribe(cl.c, sub);

    std::printf("methods:\n");
    check(cl.player("PlayPause") && waitFor(cl, [&] { return rx.play == 1; }), "PlayPause while paused -> Play");
    check(cl.player("Play") && waitFor(cl, [&] { return rx.play == 2; }), "Play");
    check(cl.player("Pause") && waitFor(cl, [&] { return rx.pause == 1; }), "Pause");
    check(cl.player("Next") && waitFor(cl, [&] { return rx.next == 1; }), "Next");
    check(cl.player("Previous") && waitFor(cl, [&] { return rx.previous == 1; }), "Previous");
    check(cl.player("Stop") && waitFor(cl, [&] { return rx.stop == 1; }), "Stop");
    {
        const bool ok = cl.player("Seek", g_variant_new("(x)", static_cast<gint64>(10'000'000))) &&
                        waitFor(cl, [&] { return rx.seeks == 1; }) && rx.seek >= kPositionMs + 10'000 && rx.seek < kPositionMs + 15'000;
        check(ok, "Seek +10 s -> onSeek " + std::to_string(rx.seek.load()));
    }
    {
        const bool ok = cl.player("SetPosition", g_variant_new("(ox)", trackId.c_str(), static_cast<gint64>(60'000'000))) &&
                        waitFor(cl, [&] { return rx.seeks == 2; }) && rx.seek == 60'000;
        check(ok, "SetPosition 60 s -> onSeek " + std::to_string(rx.seek.load()));
    }
    cl.player("SetPosition", g_variant_new("(ox)", "/org/mpris/MediaPlayer2/Track/other", static_cast<gint64>(1'000'000)));
    cl.spin(200ms);
    check(rx.seeks == 2, "SetPosition for another track ignored");
    check(cl.player("OpenUri", g_variant_new("(s)", "shadetube://jam/test")) && waitFor(cl, [&] { return rx.uris == 1; }) &&
              rx.uri == "shadetube://jam/test",
          "OpenUri -> onOpenUri");

    std::printf("property writes:\n");
    check(cl.set(kPlayer, "Volume", g_variant_new_double(0.25)) && waitFor(cl, [&] { return std::abs(rx.volume - 0.25) < 1e-9; }),
          "Volume 0.25 -> onVolume");
    check(cl.set(kPlayer, "Shuffle", g_variant_new_boolean(TRUE)) && waitFor(cl, [&] { return rx.shuffle == 1; }), "Shuffle -> onShuffle");
    check(cl.set(kPlayer, "LoopStatus", g_variant_new_string("Track")) &&
              waitFor(cl, [&] { return rx.loop == static_cast<int>(Smtc::Loop::Track); }),
          "LoopStatus Track -> onLoop");

    std::printf("root methods:\n");
    {
        GVariant* r = cl.call(kBus, kPath, kRoot, "Raise", nullptr, nullptr);
        check(r && waitFor(cl, [&] { return rx.raise == 1; }), "Raise -> onRaise");
        if (r) g_variant_unref(r);
        r = cl.call(kBus, kPath, kRoot, "Quit", nullptr, nullptr);
        check(r && waitFor(cl, [&] { return rx.quit == 1; }), "Quit -> onQuit");
        if (r) g_variant_unref(r);
    }
    check(!rx.offUiThread, "every callback on the UI thread");

    std::printf("cover across track changes:\n");
    {
        // The newest artUrl announced through PropertiesChanged (what GNOME Shell follows), next to Get's answer.
        struct Announced {
            std::mutex m;
            std::string art;
            int metadataChanges = 0;
        } ann;
        const guint artSub = g_dbus_connection_signal_subscribe(
            cl.c, nullptr, "org.freedesktop.DBus.Properties", "PropertiesChanged", kPath, kPlayer, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params, gpointer p) {
                auto* a = static_cast<Announced*>(p);
                GVariant* changed = nullptr;
                g_variant_get(params, "(&s@a{sv}@as)", nullptr, &changed, nullptr);
                if (GVariant* m = changed ? g_variant_lookup_value(changed, "Metadata", G_VARIANT_TYPE_VARDICT) : nullptr) {
                    std::lock_guard lock(a->m);
                    a->art = metaString(m, "mpris:artUrl");
                    ++a->metadataChanges;
                    g_variant_unref(m);
                }
                if (changed) g_variant_unref(changed);
            },
            &ann, nullptr);
        cl.spin(100ms);
        auto artNow = [&] {
            GVariant* m = cl.get(kPlayer, "Metadata");
            const std::string a = m ? metaString(m, "mpris:artUrl") : std::string();
            if (m) g_variant_unref(m);
            return a;
        };
        auto announced = [&] {
            std::lock_guard lock(ann.m);
            return ann.art;
        };
        auto play = [&](st::catalog::Track t) { st::Dispatcher::post([&smtc, t] { smtc.setTrack(t); }); };

        // Another song with another cover: fetched, cached, announced.
        st::catalog::Track two = testTrack(cover.port);
        two.id = "second-track";
        two.name = "İkinci şarkı";
        two.album.images = {{"http://127.0.0.1:" + std::to_string(cover.port) + "/cover-two.png", 500, 500}};
        const int servedBefore = cover.served;
        play(two);
        std::string art2;
        waitFor(cl, [&] { return !(art2 = artNow()).empty() && art2 != art; }, 5000);
        check(art2.rfind("file://", 0) == 0 && art2 != art && cover.served > servedBefore, "a new song's cover: another cached file " + art2);
        check(waitFor(cl, [&] { return announced() == art2; }), "announced in PropertiesChanged (Metadata)");
        {
            gchar* p = g_filename_from_uri(art2.c_str(), nullptr, nullptr);
            check(p && g_file_test(p, G_FILE_TEST_IS_REGULAR), "the file is there");
            g_free(p);
        }

        // A song without a cover: no artUrl (not the previous song's).
        st::catalog::Track bare = testTrack(cover.port);
        bare.id = "no-cover";
        bare.name = "Kapaksız";
        bare.album.images.clear();
        play(bare);
        check(waitFor(cl, [&] {
                  GVariant* m = cl.get(kPlayer, "Metadata");
                  const bool ok = m && metaString(m, "xesam:title") == "Kapaksız" && metaString(m, "mpris:artUrl").empty();
                  if (m) g_variant_unref(m);
                  return ok;
              }),
              "no cover: no mpris:artUrl");

        // A local file's cover (the local library's file:// URL, percent-encoded): used as it is, nothing fetched.
        const std::filesystem::path localDir = std::filesystem::path(std::getenv("SHADETUBE_DATA_DIR")) / "Müzik klasörü";
        std::filesystem::create_directories(localDir);
        const std::filesystem::path localCover = localDir / "cover.png";
        std::ofstream(localCover, std::ios::binary) << "\x89PNG";
        gchar* localUri = g_filename_to_uri(localCover.c_str(), nullptr, nullptr);
        const std::string local = localUri ? localUri : "";
        g_free(localUri);
        st::catalog::Track file = testTrack(cover.port);
        file.id = "local:0123";
        file.name = "Yerel";
        file.album.images = {{local, 0, 0}};
        const int servedBeforeLocal = cover.served;
        play(file);
        check(waitFor(cl, [&] { return artNow() == local; }) && cover.served == servedBeforeLocal, "a local file's cover: " + local);
        check(waitFor(cl, [&] { return announced() == local; }), "announced");

        // Back to the first song: its cover is still cached (no new request).
        const int servedBeforeAgain = cover.served;
        play(testTrack(cover.port));
        check(waitFor(cl, [&] { return artNow() == art; }) && cover.served == servedBeforeAgain, "the first song again: the cached cover at once");
        g_dbus_connection_signal_unsubscribe(cl.c, artSub);
    }

    std::printf("clear:\n");
    st::Dispatcher::post([&smtc] { smtc.clear(); });
    check(waitFor(cl, [&] { return cl.getString(kPlayer, "PlaybackStatus") == "Stopped"; }), "PlaybackStatus Stopped");
    {
        GVariant* m = cl.get(kPlayer, "Metadata");
        check(m && metaString(m, "xesam:title").empty(), "Metadata emptied");
        if (m) g_variant_unref(m);
    }
    done = true;
    // The name goes with the object (the main thread destroys it now).
    check(waitFor(cl, [&] { return !cl.hasOwner(kBus); }, 3000), "bus name released after ~Smtc");
}

} // namespace

int main(int argc, char** argv) {
    const bool hold = argc > 2 && std::strcmp(argv[1], "--hold") == 0;
    // The private bus, before anything connects to "the session bus" (DBUS_SESSION_BUS_ADDRESS points at it from here).
    GTestDBus* privateBus = nullptr;
    if (gchar* daemon = hold ? nullptr : g_find_program_in_path("dbus-daemon")) {
        g_free(daemon);
        privateBus = g_test_dbus_new(G_TEST_DBUS_NONE);
        g_test_dbus_up(privateBus);
        std::printf("(a private bus: %s)\n", g_test_dbus_get_bus_address(privateBus));
    }
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("shadetube-smtc-test-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    setenv("SHADETUBE_DATA_DIR", dir.c_str(), 1);
    st::log::init();
    st::ThreadPool pool(2);
    st::ThreadPool::setShared(&pool);
    st::Dispatcher::init();
    const auto uiThread = std::this_thread::get_id();

    CoverServer cover;
    if (!cover.start()) {
        std::printf("cover server failed\n");
        return 1;
    }
    int rc = 0;
    {
        auto smtc = std::make_unique<Smtc>();
        Received rx;
        auto onUi = [&] {
            if (std::this_thread::get_id() != uiThread) rx.offUiThread = true;
        };
        smtc->onButton = [&](Smtc::Button b) {
            onUi();
            switch (b) {
            case Smtc::Button::Play: ++rx.play; break;
            case Smtc::Button::Pause: ++rx.pause; break;
            case Smtc::Button::Next: ++rx.next; break;
            case Smtc::Button::Previous: ++rx.previous; break;
            case Smtc::Button::Stop: ++rx.stop; break;
            }
        };
        smtc->onSeek = [&](int64_t ms) {
            onUi();
            rx.seek = ms;
            ++rx.seeks;
        };
        smtc->onVolume = [&](double v) {
            onUi();
            rx.volume = v;
        };
        smtc->onShuffle = [&](bool on) {
            onUi();
            rx.shuffle = on ? 1 : 0;
        };
        smtc->onLoop = [&](Smtc::Loop l) {
            onUi();
            rx.loop = static_cast<int>(l);
        };
        smtc->onRaise = [&] {
            onUi();
            ++rx.raise;
        };
        smtc->onQuit = [&] {
            onUi();
            ++rx.quit;
        };
        smtc->onOpenUri = [&](const std::string& u) {
            onUi();
            rx.uri = u;
            ++rx.uris;
        };
        if (!smtc->init(nullptr)) {
            std::printf("init failed (no session bus?)\n");
            return 1;
        }
        smtc->setTrack(testTrack(cover.port));
        smtc->setNavigation(true, true);
        smtc->setTimeline(kPositionMs, kDurationMs);
        smtc->setVolume(0.8);
        smtc->setShuffle(false);
        smtc->setLoop(Smtc::Loop::Playlist);
        smtc->setPlaying(true);

        if (hold) {
            const int secs = std::atoi(argv[2]);
            std::printf("holding the player for %d s\n", secs);
            st::Dispatcher::pump(std::chrono::seconds(secs));
        } else {
            std::atomic<bool> done{false};
            std::thread client([&] { runClient(*smtc, rx, cover, done); });
            st::Dispatcher::pump(30s, [&] { return done.load(); });
            smtc.reset();   // the bus name goes
            st::Dispatcher::pump(3s, [&] { return false; });
            client.join();
            rc = g_failures ? 3 : 0;
            std::printf("\n%s\n", g_failures ? "MPRIS checks FAILED" : "all MPRIS checks passed");
        }
    }
    st::Dispatcher::shutdown();
    st::ThreadPool::setShared(nullptr);
    st::log::shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (privateBus) {
        g_test_dbus_stop(privateBus);   // not _down: GLib's shared session connection lives to the end
        g_object_unref(privateBus);
    }
    return rc;
}
