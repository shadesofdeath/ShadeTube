// Linux crash reports: a fatal signal (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT: abort / std::terminate) writes a text
// report with the signal, the faulting address and a backtrace of the crashing thread to
// <appData>/crashes/ShadeTube-<yyyymmdd-hhmmss>-<pid>.log (the newest kMaxDumps are kept), then the signal is raised
// again with its default action (a core dump when the system keeps them). The handler only uses async-signal-safe calls
// (open / write / close, backtrace_symbols_fd; log::crashFlush writes the log's waiting lines first); everything else
// is prepared by install(). It runs on an alternate signal stack, so a stack overflow on the thread that installed it
// (the UI thread) is still reported.
#include "core/CrashHandler.h"

#include "core/Log.h"
#include "core/Paths.h"

// Android has backtrace() from API 33 (older: the system's tombstone in logcat has the stack).
#if !defined(__ANDROID__) || __ANDROID_API__ >= 33
#include <execinfo.h>
#define ST_HAS_BACKTRACE 1
#endif
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <string>
#include <system_error>
#include <vector>

namespace st::crash {

namespace fs = std::filesystem;

namespace {

constexpr char kMarker[] = "unreported.txt";   // name of the newest report nobody was told about yet
constexpr char kExtension[] = ".log";

struct State {
    char dir[4096]{};
    long utcOffset = 0;              // seconds, taken at install (localtime is not async-signal-safe)
    std::atomic<int> claimed{0};     // the first crashing thread reports
    std::vector<char> altStack;
};
State g;

// ---- async-signal-safe helpers ----------------------------------------------------------------------------------

void put(int fd, const char* s) {
    size_t n = std::strlen(s);
    while (n > 0) {
        const ssize_t w = ::write(fd, s, n);
        if (w <= 0) return;
        s += w;
        n -= static_cast<size_t>(w);
    }
}

// Unsigned number to text (base 10 or 16), zero-padded to `width`.
void num(char* out, unsigned long long v, int base, int width) {
    char tmp[32];
    int n = 0;
    do {
        const int d = static_cast<int>(v % base);
        tmp[n++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
        v /= base;
    } while (v && n < 31);
    while (n < width && n < 31) tmp[n++] = '0';
    for (int i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

// Days since 1970-01-01 to y / m / d (Howard Hinnant's civil_from_days).
void civil(long long z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long yy = static_cast<long long>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int>(yy + (m <= 2));
}

const char* signalName(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV (invalid memory access)";
    case SIGBUS: return "SIGBUS (bus error)";
    case SIGILL: return "SIGILL (illegal instruction)";
    case SIGFPE: return "SIGFPE (arithmetic error)";
    case SIGABRT: return "SIGABRT (abort / std::terminate)";
    default: return "fatal signal";
    }
}

void writeReport(int sig, const siginfo_t* info) {
    const long long now = static_cast<long long>(::time(nullptr)) + g.utcOffset;
    int y;
    unsigned mo, d;
    civil(now / 86400, y, mo, d);
    const long long sec = ((now % 86400) + 86400) % 86400;
    char name[96] = "ShadeTube-";
    char buf[32];
    auto append = [&](const char* s) { std::strncat(name, s, sizeof name - std::strlen(name) - 1); };
    num(buf, static_cast<unsigned>(y), 10, 4), append(buf);
    num(buf, mo, 10, 2), append(buf);
    num(buf, d, 10, 2), append(buf);
    append("-");
    num(buf, static_cast<unsigned long long>(sec / 3600), 10, 2), append(buf);
    num(buf, static_cast<unsigned long long>(sec / 60 % 60), 10, 2), append(buf);
    num(buf, static_cast<unsigned long long>(sec % 60), 10, 2), append(buf);
    append("-");
    num(buf, static_cast<unsigned long long>(::getpid()), 10, 1), append(buf);
    append(kExtension);

    char path[sizeof g.dir + 128];
    std::strcpy(path, g.dir);
    std::strcat(path, "/");
    std::strcat(path, name);
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    put(fd, "ShadeTube crash report\nsignal: ");
    put(fd, signalName(sig));
    if (info && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)) {
        put(fd, "\naddress: 0x");
        num(buf, reinterpret_cast<uintptr_t>(info->si_addr), 16, 1);
        put(fd, buf);
    }
    put(fd, "\nbacktrace (addr2line -e <the executable> -f -C <offset> resolves the +0x... offsets):\n");
#ifdef ST_HAS_BACKTRACE
    void* frames[128];
    const int n = ::backtrace(frames, 128);
    ::backtrace_symbols_fd(frames, n, fd);
#endif
    put(fd, "maps:\n");
    // The load addresses, so the frames can be resolved later (the executable is position-independent).
    if (const int maps = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC); maps >= 0) {
        char chunk[4096];
        for (ssize_t got; (got = ::read(maps, chunk, sizeof chunk)) > 0;) (void)!::write(fd, chunk, static_cast<size_t>(got));
        ::close(maps);
    }
    ::close(fd);

    std::strcpy(path, g.dir);
    std::strcat(path, "/");
    std::strcat(path, kMarker);
    if (const int m = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); m >= 0) {
        put(m, name);
        ::close(m);
    }
}

void onSignal(int sig, siginfo_t* info, void*) {
    int expected = 0;
    if (g.claimed.compare_exchange_strong(expected, 1)) {
        log::crashFlush();   // the log's waiting lines first: the lead-up of the crash
        writeReport(sig, info);
    }
    // The default action now (SA_RESETHAND reset it): the process dies of the same signal.
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void onTerminate() {
    std::abort();   // SIGABRT -> onSignal
}

std::vector<fs::path> dumps() {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dumpDir(), ec))
        if (e.is_regular_file(ec) && e.path().extension() == kExtension && e.path().filename().string().starts_with("ShadeTube-"))
            out.push_back(e.path());
    return out;
}

void pruneOldDumps() {
    auto all = dumps();
    if (static_cast<int>(all.size()) <= kMaxDumps) return;
    std::error_code ec;
    std::sort(all.begin(), all.end(), [&](const fs::path& a, const fs::path& b) {
        return fs::last_write_time(a, ec) > fs::last_write_time(b, ec);   // newest first
    });
    for (size_t i = kMaxDumps; i < all.size(); ++i) fs::remove(all[i], ec);
}

} // namespace

fs::path dumpDir() {
    fs::path dir = paths::appData() / "crashes";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

int dumpCount() { return static_cast<int>(dumps().size()); }

void install() {
    const std::string dir = dumpDir().string();
    if (dir.size() >= sizeof g.dir) return;
    std::strcpy(g.dir, dir.c_str());
    pruneOldDumps();
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    localtime_r(&t, &local);
    g.utcOffset = local.tm_gmtoff;
    // backtrace() loads libgcc on its first call (it allocates): do that now, not while crashing.
#ifdef ST_HAS_BACKTRACE
    void* warm[4];
    ::backtrace(warm, 4);
#endif
    // An alternate stack for the handler: a stack overflow still gets its report.
    g.altStack.resize(std::max<size_t>(SIGSTKSZ, 64 * 1024));
    stack_t ss{};
    ss.ss_sp = g.altStack.data();
    ss.ss_size = g.altStack.size();
    ::sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = &onSignal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) ::sigaction(sig, &sa, nullptr);
    std::set_terminate(onTerminate);
}

std::optional<fs::path> takeUnreportedCrash() {
    const fs::path marker = dumpDir() / kMarker;
    std::FILE* f = std::fopen(marker.c_str(), "rb");
    if (!f) return std::nullopt;
    char name[128]{};
    const size_t read = std::fread(name, 1, sizeof name - 1, f);
    std::fclose(f);
    std::error_code ec;
    fs::remove(marker, ec);
    const fs::path dump = dumpDir() / std::string(name, read);
    if (read == 0 || !fs::exists(dump, ec)) return std::nullopt;
    return dump;
}

void crashForTest() {
    volatile int* p = nullptr;
    *p = 42;   // SIGSEGV -> onSignal
    std::abort();
}

} // namespace st::crash
