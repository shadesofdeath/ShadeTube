// macOS crash reports: signal handler with alternate stack + backtrace into <appData>/crashes.
#include "core/CrashHandler.h"

#include "core/Log.h"
#include "core/Paths.h"

#include <execinfo.h>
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
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace st::crash {

namespace fs = std::filesystem;

namespace {

constexpr char kMarker[] = "unreported.txt";
constexpr char kExtension[] = ".log";

struct State {
    char dir[4096]{};
    long utcOffset = 0;
    std::atomic<int> claimed{0};
    std::vector<char> altStack;
};
State g;

void put(int fd, const char* s) {
    size_t n = std::strlen(s);
    while (n > 0) {
        const ssize_t w = ::write(fd, s, n);
        if (w <= 0) return;
        s += w;
        n -= static_cast<size_t>(w);
    }
}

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

void civil(long long z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int>(yoe + era * 400);
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
}

void formatNow(char* out) {
    const time_t now = ::time(nullptr) + g.utcOffset;
    long long days = static_cast<long long>(now) / 86400;
    long long rem = static_cast<long long>(now) % 86400;
    if (rem < 0) rem += 86400, --days;
    int y = 0;
    unsigned m = 0, d = 0;
    civil(days, y, m, d);
    num(out, static_cast<unsigned>(y), 10, 4);
    num(out + 4, m, 10, 2);
    num(out + 6, d, 10, 2);
    out[8] = '-';
    num(out + 9, static_cast<unsigned>(rem / 3600), 10, 2);
    num(out + 11, static_cast<unsigned>((rem / 60) % 60), 10, 2);
    num(out + 13, static_cast<unsigned>(rem % 60), 10, 2);
    out[15] = 0;
}

const char* sigName(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGABRT: return "SIGABRT";
    default: return "SIGNAL";
    }
}

void writeReport(int sig, void* addr) {
    log::crashFlush();
    char stamp[32];
    formatNow(stamp);
    char pidStr[24];
    num(pidStr, static_cast<unsigned long long>(::getpid()), 10, 1);

    char name[96];
    std::snprintf(name, sizeof name, "ShadeTube-%s-%s%s", stamp, pidStr, kExtension);

    char path[4200];
    std::snprintf(path, sizeof path, "%s/%s", g.dir, name);
    const int fd = ::open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd >= 0) {
        put(fd, "ShadeTube crash report (macOS)\nSignal: ");
        put(fd, sigName(sig));
        if (addr) {
            char addrHex[32];
            num(addrHex, reinterpret_cast<uintptr_t>(addr), 16, 16);
            put(fd, " at 0x");
            put(fd, addrHex);
        }
        put(fd, "\n\nBacktrace:\n");
        void* frames[64];
        const int count = ::backtrace(frames, 64);
        ::backtrace_symbols_fd(frames, count, fd);
        ::close(fd);
    }

    char marker[4200];
    std::snprintf(marker, sizeof marker, "%s/%s", g.dir, kMarker);
    const int mfd = ::open(marker, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (mfd >= 0) {
        put(mfd, name);
        ::close(mfd);
    }
}

void onSignal(int sig, siginfo_t* info, void*) {
    if (g.claimed.exchange(1) == 0) writeReport(sig, info ? info->si_addr : nullptr);
    struct sigaction sa{};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    raise(sig);
}

void pruneOldDumps() {
    std::error_code ec;
    std::vector<fs::directory_entry> files;
    for (const auto& entry : fs::directory_iterator(dumpDir(), ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == kExtension) files.push_back(entry);
    }
    if (static_cast<int>(files.size()) <= kMaxDumps) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        std::error_code e1, e2;
        return a.last_write_time(e1) > b.last_write_time(e2);
    });
    for (size_t i = static_cast<size_t>(kMaxDumps); i < files.size(); ++i) fs::remove(files[i].path(), ec);
}

} // namespace

fs::path dumpDir() {
    fs::path dir = paths::appData() / "crashes";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

int dumpCount() {
    std::error_code ec;
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dumpDir(), ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == kExtension) ++count;
    }
    return count;
}

std::optional<fs::path> takeUnreportedCrash() {
    const fs::path marker = dumpDir() / kMarker;
    std::ifstream in(marker);
    if (!in) return std::nullopt;
    std::string name;
    std::getline(in, name);
    in.close();
    std::error_code ec;
    fs::remove(marker, ec);
    if (name.empty()) return std::nullopt;
    fs::path p = dumpDir() / name;
    return fs::is_regular_file(p, ec) ? std::optional<fs::path>(p) : std::nullopt;
}

void install() {
    const fs::path dir = dumpDir();
    std::snprintf(g.dir, sizeof g.dir, "%s", dir.c_str());
    time_t now = ::time(nullptr);
    struct tm localTm{};
    if (localtime_r(&now, &localTm)) g.utcOffset = localTm.tm_gmtoff;
    pruneOldDumps();

    g.altStack.resize(SIGSTKSZ > 65536 ? SIGSTKSZ : 65536);
    stack_t ss{};
    ss.ss_sp = g.altStack.data();
    ss.ss_size = g.altStack.size();
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = &onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);

    std::set_terminate([] {
        if (g.claimed.exchange(1) == 0) writeReport(SIGABRT, nullptr);
        std::abort();
    });
}

[[noreturn]] void crashForTest() {
    volatile int* p = nullptr;
    *p = 42;
    std::abort();
}

} // namespace st::crash
