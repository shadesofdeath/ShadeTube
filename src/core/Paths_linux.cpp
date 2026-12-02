// Linux: XDG base directories (see Paths.h).
#include "core/Paths.h"

#include <glib.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>

namespace st::paths {

namespace fs = std::filesystem;

namespace {

fs::path ensure(fs::path p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    return p;
}

// SHADETUBE_DATA_DIR (dev / tests): every file in that one folder, laid out as on Windows.
const fs::path* overrideDir() {
    static const fs::path dir = [] {
        const char* v = std::getenv("SHADETUBE_DATA_DIR");
        return v && *v ? fs::path(v) : fs::path();
    }();
    return dir.empty() ? nullptr : &dir;
}

// GLib reads $XDG_*_HOME and falls back to the spec's defaults under $HOME.
fs::path home(const char* (*xdg)()) { return fs::path(xdg()) / "ShadeTube"; }
const char* dataHome() { return g_get_user_data_dir(); }
const char* configHome() { return g_get_user_config_dir(); }
const char* cacheHome() { return g_get_user_cache_dir(); }
const char* stateHome() {
#if GLIB_CHECK_VERSION(2, 72, 0)
    return g_get_user_state_dir();
#else
    static const std::string dir = [] {
        const char* v = std::getenv("XDG_STATE_HOME");
        return v && *v == '/' ? std::string(v) : std::string(g_get_home_dir()) + "/.local/state";
    }();
    return dir.c_str();
#endif
}

} // namespace

const fs::path& appData() {
    static const fs::path dir = overrideDir() ? ensure(*overrideDir()) : ensure(home(dataHome));
    return dir;
}

fs::path logDir() { return ensure(overrideDir() ? appData() / "logs" : home(stateHome) / "logs"); }
fs::path cacheDir() { return ensure(overrideDir() ? appData() / "cache" : home(cacheHome)); }
fs::path imageCacheDir() { return ensure(cacheDir() / "images"); }

fs::path downloadsDir() {
    const char* music = g_get_user_special_dir(G_USER_DIRECTORY_MUSIC);
    const fs::path base = music && *music ? fs::path(music) : fs::path(g_get_home_dir()) / "Music";
    return ensure(base / "ShadeTube");
}

fs::path settingsFile() {
    if (overrideDir()) return appData() / "settings.json";
    return ensure(home(configHome)) / "settings.json";
}

fs::path runtimeDir() {
    static const fs::path dir = [] {
        fs::path p = overrideDir() ? appData() / "run" : home(g_get_user_runtime_dir);
        std::error_code ec;
        fs::create_directories(p, ec);
        ::chmod(p.c_str(), 0700);   // sockets and locks: this user only
        return p;
    }();
    return dir;
}

} // namespace st::paths
