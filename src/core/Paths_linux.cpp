// Linux: XDG base directories (see Paths.h).
#include "core/Paths.h"

#include <glib.h>

#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>   // _NSGetExecutablePath
#endif

#include <cstdlib>
#include <cstring>
#include <string>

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

fs::path executable() {
    std::error_code ec;
#ifdef __APPLE__
    // No /proc on macOS: dyld's path of the main image (may hold symlinks or "./"), resolved like /proc/self/exe's link.
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    buf.resize(std::strlen(buf.c_str()));
    fs::path p = fs::canonical(buf, ec);
#else
    fs::path p = fs::read_symlink("/proc/self/exe", ec);
#endif
    return ec ? fs::path{} : p;
}

} // namespace st::paths
