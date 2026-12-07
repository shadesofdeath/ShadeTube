#include "core/Log.h"

#include "core/Paths.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <ctime>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace st::log {

namespace {
std::mutex g_mutex;
#ifdef _WIN32
HANDLE g_file = INVALID_HANDLE_VALUE;
#else
int g_fd = -1;
#endif

// DBG / INF lines wait here and reach the file together: at a WRN / ERR line, when the buffer is full, at the first
// line a second after the oldest waiting one, at shutdown - and from the crash handlers (crashFlush), so a crash keeps
// its lead-up. A fixed buffer: the crash path neither allocates nor locks.
constexpr size_t kPending = 16 * 1024;
char g_pending[kPending];
std::atomic<size_t> g_used{0};
std::chrono::steady_clock::time_point g_oldest;   // when the first waiting line came

bool isOpen() {
#ifdef _WIN32
    return g_file != INVALID_HANDLE_VALUE;
#else
    return g_fd >= 0;
#endif
}

// Appends to the file. The file was opened for appending, so lines of several processes never overlap.
void writeOut(const char* data, size_t n) {
#ifdef _WIN32
    while (n > 0) {
        DWORD w = 0;
        if (!WriteFile(g_file, data, static_cast<DWORD>(std::min<size_t>(n, 1u << 30)), &w, nullptr) || w == 0) return;
        data += w;
        n -= w;
    }
#else
    while (n > 0) {
        const ssize_t w = ::write(g_fd, data, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        data += w;
        n -= static_cast<size_t>(w);
    }
#endif
}

// g_mutex held.
void flushLocked() {
    const size_t n = g_used.load(std::memory_order_relaxed);
    if (n > 0 && isOpen()) writeOut(g_pending, n);
    g_used.store(0, std::memory_order_release);
}

const char* levelName(Level l) {
    switch (l) {
    case Level::Debug: return "DBG";
    case Level::Info: return "INF";
    case Level::Warn: return "WRN";
    default: return "ERR";
    }
}
} // namespace

void init() {
    std::lock_guard lock(g_mutex);
    if (isOpen()) return;
    const auto dir = paths::logDir();
    const auto path = dir / L"shadetube.log";
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > 2 * 1024 * 1024)
        std::filesystem::rename(path, dir / L"shadetube.old.log", ec);
    // Shared: an instance started while the previous one is still finishing its workers (the single-instance mutex is
    // released as soon as the windows close) must still get a log. Appending: each write goes to the end.
#ifdef _WIN32
    g_file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);   // as _wfsopen("ab", _SH_DENYNO)
#else
    g_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
#endif
}

void shutdown() {
    std::lock_guard lock(g_mutex);
    flushLocked();
#ifdef _WIN32
    if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;
#else
    if (g_fd >= 0) ::close(g_fd);
    g_fd = -1;
#endif
}

void crashFlush() {
    // No lock (the crashing thread may hold it): the lines committed so far. A line another thread is copying in right
    // now is not counted yet; at worst a flush running meanwhile writes some lines twice.
    const size_t n = std::min(g_used.load(std::memory_order_acquire), kPending);
    if (n > 0 && isOpen()) writeOut(g_pending, n);
    g_used.store(0, std::memory_order_relaxed);
}

void write(Level level, std::string_view tag, std::string_view message) {
#ifdef NDEBUG
    if (level == Level::Debug) return;
#endif
#ifdef _WIN32
    const auto now = std::chrono::current_zone()->to_local(std::chrono::system_clock::now());
    const std::string line = std::format("{:%H:%M:%S} [{}] {:<8} {}\n",
                                         std::chrono::floor<std::chrono::milliseconds>(now), levelName(level), tag,
                                         message);
    OutputDebugStringW(toWide(line).c_str());
#else
    // libstdc++ 13 has no time zone database (current_zone): the C library's local time.
    const auto now = std::chrono::system_clock::now();
    const std::time_t secs = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
    localtime_r(&secs, &local);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::string line = std::format("{:02}:{:02}:{:02}.{:03} [{}] {:<8} {}\n", local.tm_hour, local.tm_min,
                                         local.tm_sec, ms, levelName(level), tag, message);
    // The terminal a developer started it from (stderr), as OutputDebugString shows it in the debugger on Windows.
    static const bool toStderr = isatty(STDERR_FILENO) != 0;
    if (toStderr) std::fwrite(line.data(), 1, line.size(), stderr);
#ifdef __ANDROID__
    // logcat (adb logcat -s ShadeTube), as the terminal on a desktop.
    static constexpr int kPriority[] = {ANDROID_LOG_DEBUG, ANDROID_LOG_INFO, ANDROID_LOG_WARN, ANDROID_LOG_ERROR};
    const int lv = static_cast<int>(level);
    __android_log_print(lv >= 0 && lv < 4 ? kPriority[lv] : ANDROID_LOG_INFO, "ShadeTube", "%-8.*s %.*s",
                        static_cast<int>(tag.size()), tag.data(), static_cast<int>(message.size()), message.data());
#endif
#endif
    std::lock_guard lock(g_mutex);
    if (!isOpen()) return;
    const auto tick = std::chrono::steady_clock::now();
    size_t used = g_used.load(std::memory_order_relaxed);
    if (used + line.size() > kPending) {
        flushLocked();
        used = 0;
    }
    if (line.size() > kPending) {
        writeOut(line.data(), line.size());   // a huge line: straight to the file
        return;
    }
    if (used == 0) g_oldest = tick;
    std::memcpy(g_pending + used, line.data(), line.size());
    g_used.store(used + line.size(), std::memory_order_release);
    if (level >= Level::Warn || tick - g_oldest >= std::chrono::seconds(1)) flushLocked();
}

} // namespace st::log
