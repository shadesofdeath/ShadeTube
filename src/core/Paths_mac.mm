// macOS standard directories (Application Support, Caches, Logs, Temporary) + SHADETUBE_DATA_DIR override.
#include "core/Paths.h"

#import <Foundation/Foundation.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>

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

const fs::path* overrideDir() {
    static const fs::path dir = [] {
        const char* v = std::getenv("SHADETUBE_DATA_DIR");
        return v && *v ? fs::path(v) : fs::path();
    }();
    return dir.empty() ? nullptr : &dir;
}

fs::path macDir(NSSearchPathDirectory which, const char* fallbackSuffix) {
    @autoreleasepool {
        NSArray<NSString*>* urls = NSSearchPathForDirectoriesInDomains(which, NSUserDomainMask, YES);
        if (urls.count > 0 && urls.firstObject.length > 0) {
            return fs::path(urls.firstObject.UTF8String) / "ShadeTube";
        }
        const char* home = std::getenv("HOME");
        return fs::path(home ? home : "/tmp") / fallbackSuffix / "ShadeTube";
    }
}

} // namespace

const fs::path& appData() {
    static const fs::path dir = overrideDir() ? ensure(*overrideDir())
                                              : ensure(macDir(NSApplicationSupportDirectory, "Library/Application Support"));
    return dir;
}

fs::path logDir() {
    if (overrideDir()) return ensure(appData() / "logs");
    @autoreleasepool {
        const char* home = std::getenv("HOME");
        return ensure(fs::path(home ? home : "/tmp") / "Library/Logs/ShadeTube");
    }
}

fs::path cacheDir() {
    return ensure(overrideDir() ? appData() / "cache" : macDir(NSCachesDirectory, "Library/Caches"));
}

fs::path imageCacheDir() { return ensure(cacheDir() / "images"); }

fs::path downloadsDir() { return ensure(appData() / "downloads"); }

fs::path settingsFile() { return appData() / "settings.json"; }

fs::path runtimeDir() {
    static const fs::path dir = [] {
        fs::path p;
        if (overrideDir()) {
            p = appData() / "run";
        } else {
            @autoreleasepool {
                NSString* tmp = NSTemporaryDirectory();
                p = fs::path(tmp.UTF8String) / "ShadeTube-run";
            }
        }
        std::error_code ec;
        fs::create_directories(p, ec);
        ::chmod(p.c_str(), 0700);
        return p;
    }();
    return dir;
}

fs::path executable() {
    std::error_code ec;
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    buf.resize(std::strlen(buf.c_str()));
    fs::path p = fs::canonical(buf, ec);
    return ec ? fs::path{} : p;
}

} // namespace st::paths
