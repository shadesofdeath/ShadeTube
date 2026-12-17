// app/Installer on Linux: there is no per-user install of our own (a package manager, Flathub or an AppImage the user
// keeps puts the app on the system and removes it), so the app never shows "Kurulu" / "Uygulamayı kaldır" (installedExe
// is empty). What the shared code still calls: the running exe's location, the command-line check and starting a
// process (now, or once this one has exited). The Windows-only parts of Installer.h (shortcuts, the uninstall key,
// the app identity, the setup's install / uninstall) have no Linux definition: using one is a link error on purpose.
#include "app/Installer.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#endif

#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>

extern char** environ;

namespace st::app::installer {

namespace fs = std::filesystem;

namespace {

constexpr const char* kTag = "install";

fs::path selfExe() { return paths::executable(); }

std::vector<std::string> splitArgs(const std::wstring& args) {
    std::vector<std::string> out;
    std::wistringstream in(args);
    for (std::wstring a; in >> a;) out.push_back(toUtf8(a));
    return out;
}

// posix_spawn of `exe args...` in a new session (it outlives us, no terminal signals); false when it did not start.
bool spawnDetached(const fs::path& exe, const std::vector<std::string>& args) {
    std::vector<std::string> argv{exe.string()};
    argv.insert(argv.end(), args.begin(), args.end());
    std::vector<char*> raw;
    for (auto& a : argv) raw.push_back(a.data());
    raw.push_back(nullptr);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, argv[0].c_str(), nullptr, &attr, raw.data(), environ);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        ST_LOG_WARN(kTag, "starting {} failed (errno {})", argv[0], rc);
        return false;
    }
    return true;
}

std::mutex g_afterExitMutex;
std::vector<std::pair<fs::path, std::vector<std::string>>> g_afterExit;

void runAfterExit() {
    std::lock_guard lock(g_afterExitMutex);
    for (const auto& [exe, args] : g_afterExit) spawnDetached(exe, args);
    g_afterExit.clear();
}

} // namespace

Locations locations() {
    Locations l;
    l.exe = selfExe();
    l.dir = l.exe.parent_path();
    return l;
}

std::optional<fs::path> installedExe() { return std::nullopt; }
bool runningInstalled() { return false; }
void refreshRegistration() {}

void uninstall(bool) { ST_LOG_WARN(kTag, "uninstall is the package manager's job on Linux"); }

void launchAfterExit(const fs::path& exe, std::wstring args) {
    static std::once_flag once;
    std::call_once(once, [] { std::atexit(runAfterExit); });
    std::lock_guard lock(g_afterExitMutex);
    g_afterExit.emplace_back(exe, splitArgs(args));
}

bool launch(const fs::path& exe, const std::wstring& args) { return spawnDetached(exe, splitArgs(args)); }

bool hasArg(std::wstring_view flag) {
#ifdef __APPLE__
    const int argc = *_NSGetArgc();
    char** argv = *_NSGetArgv();
    for (int idx = 1; idx < argc; ++idx) {
        if (!argv[idx]) continue;
        const std::wstring arg = toWide(argv[idx]);
        if (arg.size() == flag.size()) {
            bool same = true;
            for (size_t i = 0; i < arg.size() && same; ++i) same = std::towlower(arg[i]) == std::towlower(flag[i]);
            if (same) return true;
        }
    }
    return false;
#else
    std::ifstream in("/proc/self/cmdline", std::ios::binary);
    const std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t start = all.find('\0');   // argv[0] is the exe
    while (start != std::string::npos && start + 1 < all.size()) {
        const size_t end = all.find('\0', start + 1);
        const std::wstring arg = toWide(all.substr(start + 1, end == std::string::npos ? std::string::npos : end - start - 1));
        if (arg.size() == flag.size()) {
            bool same = true;
            for (size_t i = 0; i < arg.size() && same; ++i) same = std::towlower(arg[i]) == std::towlower(flag[i]);
            if (same) return true;
        }
        start = end;
    }
    return false;
#endif
}

// The data folder is never deleted from the app on Linux (no uninstall), so no other instance can be in its way.
bool otherInstanceRunning() { return false; }

} // namespace st::app::installer
