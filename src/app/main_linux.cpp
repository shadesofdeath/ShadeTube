// ShadeTube entry point on Linux: the same startup and shutdown order as main.cpp (Windows), with a GtkApplication as
// the single instance (app/Instance.h): a second launch hands over what it was started for and exits; a launch while
// the instance is exiting becomes the next instance once the old process has finished (the instance lock).
#include "app/App.h"
#include "app/AppContext.h"
#include "app/Autostart.h"
#include "app/Instance.h"
#include "app/ProxySettings.h"
#include "app/ThemeStudio.h"
#include "app/WinShell.h"
#include "core/CrashHandler.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"
#include "gfx/Device.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/Anim.h"
#include "ui/Controls.h"

#include <glib-unix.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#ifdef __APPLE__
#include <fstream>
#include <iterator>
#endif

namespace {

std::optional<st::ThemeMode> themeArg(const std::string& v) {
    if (v == "light") return st::ThemeMode::Light;
    if (v == "dark") return st::ThemeMode::Dark;
    if (v == "system") return st::ThemeMode::System;
    return std::nullopt;
}

// A positional argument the desktop file passes (Exec=... %U): a shadetube: / spotify: / web link.
bool looksLikeLink(const std::string& a) { return !a.empty() && a[0] != '-' && a.find(':') != std::string::npos; }

st::app::LaunchOptions parseArgs(int argc, char** argv) {
    st::app::LaunchOptions o;
    const std::string autostartFlag = st::toUtf8(st::app::autostart::kFlag);
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--preview") o.preview = true;
        else if (a == "--login") o.login = true;
        else if (a == "--play" && i + 1 < argc) o.previewPlay = argv[++i];
        else if (a == "--download" && i + 1 < argc) o.download = argv[++i];
        else if (a == "--open-link" && i + 1 < argc) o.openLink = st::toWide(argv[++i]);
        else if (a == "--play-episode" && i + 1 < argc) o.playEpisode = argv[++i];
        else if (a == "--route" && i + 1 < argc) o.route = argv[++i];
        else if (a == "--mini") o.mini = true;
        else if (a == "--command" && i + 1 < argc) o.command = st::app::winshell::parseCommand(st::toWide(argv[++i]));
        else if (a == "--crash-test") o.crashTest = true;
        else if (a == autostartFlag) o.autostart = true;
        else if (a == "--palette") o.palette = (i + 1 < argc && argv[i + 1][0] != '-') ? st::toWide(argv[++i]) : std::wstring();
        else if (a == "--restart-after" && i + 1 < argc) o.restartAfterPid = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--theme" && i + 1 < argc) {
            if (auto m = themeArg(argv[++i])) o.theme = m;
        } else if (a == "--toast-at" && i + 2 < argc) {
            o.toastAtMs = std::atoi(argv[++i]);
            o.toastText = st::toWide(argv[++i]);
        } else if (a == "--theme-at" && i + 2 < argc) {
            o.themeSwitchAtMs = std::atoi(argv[++i]);
            if (auto m = themeArg(argv[++i])) o.themeSwitchTo = *m;
            else o.themeSwitchAtMs = 0;
        } else if (a == "--screenshot" && i + 2 < argc) {
            o.screenshotAfterMs = std::atoi(argv[++i]);
            o.screenshotPath = st::toWide(argv[++i]);
        } else if (looksLikeLink(a) && o.openLink.empty()) {
            o.openLink = st::toWide(a);
        }
    }
    return o;
}

// --restart-after <pid>: the old instance finishes saving and exits first (at most 15 s).
void waitForExit(uint32_t pid) {
    if (!pid || pid == static_cast<uint32_t>(getpid())) return;
#ifdef SYS_pidfd_open
    const int fd = static_cast<int>(syscall(SYS_pidfd_open, static_cast<pid_t>(pid), 0));
    if (fd >= 0) {
        pollfd p{fd, POLLIN, 0};
        poll(&p, 1, 15000);
        close(fd);
        return;
    }
#endif
    for (int i = 0; i < 150 && kill(static_cast<pid_t>(pid), 0) == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// The instance lock (see app/Instance.h): held by this process until its end. Waits up to `ms` for an exiting one.
int takeInstanceLock(int ms) {
    std::error_code ec;
    std::filesystem::create_directories(st::paths::appData(), ec);
    const std::string path = (st::paths::appData() / "instance.lock").string();
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;   // no lock possible (read-only profile?): carry on without one
    for (int waited = 0;; waited += 100) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK && errno != EINTR) return fd;
        if (waited >= ms) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    close(fd);
    return -2;   // still held: the old instance didn't finish
}

void releaseInstanceLock(int fd) {
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    close(fd);
}

#ifdef __APPLE__
// A self-contained ShadeTube.app (packaging/macos/bundle-app.sh) carries GTK's runtime data in Contents/Resources:
// point GLib, GTK, gdk-pixbuf and fontconfig at it before anything reads them, so nothing comes from a Homebrew that
// may or may not be there. A build that links Homebrew (the build folder, make-app.sh) has no loaders.cache there
// and keeps the defaults.
void useBundledRuntime() {
    const std::filesystem::path exe = st::paths::executable();
    if (exe.empty()) return;
    const std::filesystem::path contents = exe.parent_path().parent_path();   // MacOS/..
    const std::filesystem::path res = contents / "Resources";
    std::ifstream in(res / "lib/gdk-pixbuf-2.0/2.10.0/loaders.cache", std::ios::binary);
    if (!in) return;
    // The cache names the loaders relative to Contents ("PlugIns/gdk-pixbuf/..."); gdk-pixbuf needs absolute paths.
    // A copy with this bundle's paths in the user's temp folder, for this process. gdk-pixbuf reads it once, when the
    // formats are first listed: that happens right here, and then the copy goes, so none is left behind (a downloaded
    // app may run from a new App Translocation path at every launch). The loaders load later from the paths read.
    std::string cache{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const std::string from = "\"PlugIns/", to = "\"" + contents.string() + "/PlugIns/";
    for (size_t p = 0; (p = cache.find(from, p)) != std::string::npos; p += to.size())
        cache.replace(p, from.size(), to);
    const std::string file =
        (std::filesystem::path(g_get_tmp_dir()) / ("ShadeTube-loaders-" + std::to_string(getpid()) + ".cache")).string();
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << cache;
    out.close();
    if (out) {
        g_setenv("GDK_PIXBUF_MODULE_FILE", file.c_str(), TRUE);
        g_slist_free(gdk_pixbuf_get_formats());   // gdk-pixbuf reads the cache now
    }
    std::remove(file.c_str());
    const std::string share = (res / "share").string();
    g_setenv("XDG_DATA_DIRS", share.c_str(), TRUE);   // icon themes, GTK's data (GLib's default: Homebrew's share)
    g_setenv("GSETTINGS_SCHEMA_DIR", (share + "/glib-2.0/schemas").c_str(), TRUE);
    g_setenv("GTK_DATA_PREFIX", res.c_str(), TRUE);   // instead of GTK's own Homebrew prefix
    g_setenv("GTK_EXE_PREFIX", res.c_str(), TRUE);
    g_setenv("GIO_MODULE_DIR", (res / "lib/gio/modules").c_str(), TRUE);   // empty (bundle-app.sh): never Homebrew's
    g_setenv("FONTCONFIG_PATH", (res / "etc/fonts").c_str(), TRUE);
    g_setenv("FONTCONFIG_FILE", (res / "etc/fonts/fonts.conf").c_str(), TRUE);
}
#endif

// A fatal error before / outside the app's own UI: a GTK alert (its own little loop), and stderr.
void showFatal(const std::string& text) {
    std::fprintf(stderr, "ShadeTube: %s\n", text.c_str());
    if (!gdk_display_get_default()) return;
    GtkAlertDialog* d = gtk_alert_dialog_new("%s", text.c_str());
    gtk_alert_dialog_set_modal(d, TRUE);
    GMainLoop* loop = g_main_loop_new(nullptr, FALSE);
    gtk_alert_dialog_choose(
        d, nullptr, nullptr, [](GObject*, GAsyncResult*, gpointer l) { g_main_loop_quit(static_cast<GMainLoop*>(l)); }, loop);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    g_object_unref(d);
}

void addAction(GApplication* app, const char* name, const GVariantType* param, GCallback cb) {
    GSimpleAction* a = g_simple_action_new(name, param);
    g_signal_connect(a, "activate", cb, nullptr);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(a));
    g_object_unref(a);
}

} // namespace

int main(int argc, char** argv) {
#ifdef __APPLE__
    useBundledRuntime();   // first: GLib reads some of these once
#endif
    // Our own SIGPIPE handling: a socket a peer closed must fail a send, not end the process.
    std::signal(SIGPIPE, SIG_IGN);
    st::crash::install();
    const auto options = parseArgs(argc, argv);
    // Restart (Ayarlar > Dil): let the old instance finish saving and release the instance first.
    waitForExit(options.restartAfterPid);
    auto& settings = st::Settings::get();
    settings.load();
    st::i18n::init(settings.language);   // UI language is fixed for the process (Ayarlar: applies after a restart)

    // The app's identity: the Wayland app_id / X11 WM_CLASS of every window (the desktop file's name), the name the
    // desktop shows.
    const std::string appId = st::app::instance::appId();
    g_set_prgname(appId.c_str());
    g_set_application_name("ShadeTube");

    // Single instance (dev flags excepted, as on Windows): a running ShadeTube gets this launch.
    const bool unique = !options.preview && options.screenshotAfterMs == 0;
    GtkApplication* gapp = gtk_application_new(appId.c_str(), unique ? G_APPLICATION_DEFAULT_FLAGS : G_APPLICATION_NON_UNIQUE);
    GApplication* app = G_APPLICATION(gapp);
    // The instance's actions (also what a second launch calls; notifications use show-window).
    addAction(app, "show-window", nullptr, G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer) { st::app::instance::deliverActivate(); }));
    addAction(app, "open-link", G_VARIANT_TYPE_STRING, G_CALLBACK(+[](GSimpleAction*, GVariant* v, gpointer) {
                  if (v) st::app::instance::deliverOpenLink(st::toWide(g_variant_get_string(v, nullptr)));
              }));
    addAction(app, "command", G_VARIANT_TYPE_STRING, G_CALLBACK(+[](GSimpleAction*, GVariant* v, gpointer) {
                  if (v) st::app::instance::deliverCommand(st::toWide(g_variant_get_string(v, nullptr)));
              }));
    g_signal_connect(app, "activate", G_CALLBACK(+[](GApplication*, gpointer) { st::app::instance::deliverActivate(); }), nullptr);

    GError* err = nullptr;
    const bool registered = g_application_register(app, nullptr, &err);
    if (!registered) {
        // No session bus (a bare X / console session): no single-instance check, no D-Bus features; still the app.
        std::fprintf(stderr, "ShadeTube: no application registration (%s)\n", err ? err->message : "?");
        if (err) g_clear_error(&err);
        gtk_init();
    }
    if (registered && g_application_get_is_remote(app)) {
        // A ShadeTube runs: hand over what this launch is for and exit (no UI of our own).
        if (options.command != st::app::winshell::Command::None) {
            const std::string name = st::toUtf8(st::app::winshell::commandName(options.command));
            g_action_group_activate_action(G_ACTION_GROUP(app), "command", g_variant_new_string(name.c_str()));
        } else if (!options.openLink.empty()) {
            g_action_group_activate_action(G_ACTION_GROUP(app), "open-link", g_variant_new_string(st::toUtf8(options.openLink).c_str()));
        } else if (!options.autostart) {   // a sign-in start while ShadeTube already runs: nothing to do
            g_application_activate(app);
        }
        if (GDBusConnection* bus = g_application_get_dbus_connection(app)) g_dbus_connection_flush_sync(bus, nullptr, nullptr);
        g_object_unref(gapp);
        return 0;
    }
    // This is the instance. One that is still exiting (it gave the name up already) is waited for: its files first.
    int lock = takeInstanceLock(unique ? 20000 : 0);
    if (lock == -2) {
        if (unique) {
            std::fprintf(stderr, "ShadeTube: the previous instance has not finished exiting\n");
            g_object_unref(gapp);
            return 0;
        }
        lock = -1;   // a dev capture beside a running instance: no lock of its own
    }
    if (unique) settings.load();   // what an exited instance saved on its way out

    st::log::init();
    ST_LOG_INFO("app", "ShadeTube starting (application id {}{})", appId, registered ? "" : ", not registered");
    if (options.crashTest) st::crash::crashForTest();
    st::ui::motion::setReduced(settings.reduceMotion);
    st::ui::setFlatSeek(!settings.seekWave);
    st::app::proxysettings::applySaved();   // the app-wide proxy, before the first request

    auto pool = std::make_unique<st::ThreadPool>(std::clamp(std::thread::hardware_concurrency(), 4u, 8u));
    st::ThreadPool::setShared(pool.get());
    st::Dispatcher::init();
    st::app::proxysettings::installNotices();
    // SIGTERM (the session ending, systemd, kill), SIGINT (Ctrl+C in a terminal) and SIGHUP take the way out of
    // "Çıkış" (settings, the queue and the window placements saved) instead of the default instant end. A second
    // one, or one while there is no App to quit, ends the process as before.
    for (const int sig : {SIGTERM, SIGINT, SIGHUP})
        g_unix_signal_add(sig, +[](gpointer p) -> gboolean {
            const int sig = GPOINTER_TO_INT(p);
            static bool quitting = false;
            const auto& quit = st::app::ctx().quitApp;
            if (quitting || !quit) {
                std::signal(sig, SIG_DFL);
                std::raise(sig);
                return G_SOURCE_REMOVE;
            }
            quitting = true;
            ST_LOG_INFO("app", "signal {}: quitting", sig);
            quit();
            return G_SOURCE_CONTINUE;
        }, GINT_TO_POINTER(sig));

    int code = 0;
    try {
        st::gfx::Device::get().init();
        st::gfx::Fonts::init();
        const st::ThemeMode themeMode = options.theme.value_or(settings.theme);
        const bool light = st::app::resolveLightTheme(themeMode);
        ST_LOG_INFO("theme", "{} theme (mode {}{})", light ? "light" : "dark",
                    themeMode == st::ThemeMode::System ? "system" : themeMode == st::ThemeMode::Light ? "light" : "dark",
                    options.theme ? ", --theme" : "");
        st::app::themes::startup(light);
        st::app::App a(options);
        code = a.run();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("app", "fatal: {}", e.what());
        const std::wstring text =
            st::i18n::format(st::tr(L"ShadeTube beklenmedik bir hata nedeniyle kapanıyor.\n\n{}"), {st::toWide(e.what())});
        showFatal(st::toUtf8(text));
        code = 1;
    }
    // The instance lock stays ours until the very end: a launch meanwhile waits for this process.
    st::app::proxysettings::uninstallNotices();
    st::Dispatcher::shutdown();
    if (!pool->waitIdle(std::chrono::milliseconds(1500)) || st::app::App::servicesKept()) {
        ST_LOG_WARN("app", "exit {}: {} pool task(s) still running; ending the process", code, pool->running());
        st::log::shutdown();
        releaseInstanceLock(lock);
        std::fflush(nullptr);
        _exit(code);
    }
    pool.reset();
    st::ThreadPool::setShared(nullptr);
    st::gfx::Device::get().shutdown();
    ST_LOG_INFO("app", "exit {}", code);
    st::log::shutdown();
    g_object_unref(gapp);
    releaseInstanceLock(lock);
    return code;
}
