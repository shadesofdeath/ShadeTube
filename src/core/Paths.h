#pragma once
// Where the app keeps its files. SHADETUBE_DATA_DIR (dev / tests) puts everything (settings, logs, caches) in that one
// folder instead, so a test run never touches the user's profile.
//
// Windows: everything under %LOCALAPPDATA%\ShadeTube (created on first use).
// Linux (XDG base directories; Flatpak points them into ~/.var/app/<id>/):
//   appData()       $XDG_DATA_HOME/ShadeTube    (~/.local/share/ShadeTube: library, session, accounts, lists...)
//   settingsFile()  $XDG_CONFIG_HOME/ShadeTube/settings.json   (~/.config/ShadeTube)
//   cacheDir()      $XDG_CACHE_HOME/ShadeTube   (~/.cache/ShadeTube: disposable)
//   logDir()        $XDG_STATE_HOME/ShadeTube/logs   (~/.local/state/ShadeTube/logs)
//   runtimeDir()    $XDG_RUNTIME_DIR/ShadeTube  (sockets, locks; 0700, gone at logout)
#include <filesystem>

namespace st::paths {

const std::filesystem::path& appData();
std::filesystem::path logDir();
std::filesystem::path cacheDir();      // disposable: images, stream metadata
std::filesystem::path imageCacheDir();
std::filesystem::path downloadsDir();  // default for offline downloads (the user's Music folder \ ShadeTube)
std::filesystem::path settingsFile();
std::filesystem::path runtimeDir();    // per-session, private (Windows: appData())
#ifndef _WIN32
std::filesystem::path executable();    // the running binary, resolved (Linux: /proc/self/exe; macOS: _NSGetExecutablePath)
#endif

} // namespace st::paths
