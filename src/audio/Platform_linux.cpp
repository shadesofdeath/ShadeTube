// Linux side of audio/Platform.h: eventfd events, the monotonic tick, thread names, the SIGBUS-guarded copy.
#include "audio/Platform.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csetjmp>
#include <csignal>
#include <mutex>
#include <thread>

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace st::audio::plat {

namespace {

struct Event {
    int fd = -1;
    bool manual = false;
};

uint64_t nowMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1'000'000u;
}

} // namespace

void* createEvent(bool manualReset, bool initialState) {
    const int fd = eventfd(initialState ? 1u : 0u, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return nullptr;
    return new Event{fd, manualReset};
}

void closeEvent(void* e) {
    if (!e) return;
    auto* ev = static_cast<Event*>(e);
    close(ev->fd);
    delete ev;
}

void setEvent(void* e) {
    if (!e) return;
    const uint64_t one = 1;
    // The counter only has to be non-zero; a full counter (never in practice) is still set.
    [[maybe_unused]] const ssize_t r = write(static_cast<Event*>(e)->fd, &one, sizeof one);
}

void resetEvent(void* e) {
    if (!e) return;
    uint64_t v = 0;
    [[maybe_unused]] const ssize_t r = read(static_cast<Event*>(e)->fd, &v, sizeof v);
}

int eventFd(void* e) { return e ? static_cast<Event*>(e)->fd : -1; }

bool consumeEvent(void* e) {
    if (!e) return false;
    auto* ev = static_cast<Event*>(e);
    if (ev->manual) return true;
    uint64_t v = 0;
    return read(ev->fd, &v, sizeof v) == static_cast<ssize_t>(sizeof v);
}

int waitAny(void* const* events, int count, uint32_t timeoutMs) {
    if (count <= 0) {
        if (timeoutMs != kInfinite) sleepMs(timeoutMs);
        return -1;
    }
    pollfd fds[8];
    const int n = std::min(count, 8);
    for (int i = 0; i < n; ++i) fds[i] = {eventFd(events[i]), POLLIN, 0};
    const uint64_t deadline = timeoutMs == kInfinite ? 0 : nowMs() + timeoutMs;
    for (;;) {
        int wait = -1;
        if (timeoutMs != kInfinite) {
            const uint64_t now = nowMs();
            wait = now >= deadline ? 0 : static_cast<int>(std::min<uint64_t>(deadline - now, 0x7FFFFFFF));
        }
        const int r = poll(fds, static_cast<nfds_t>(n), wait);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        for (int i = 0; i < n; ++i) {
            if (!(fds[i].revents & POLLIN)) continue;
            if (consumeEvent(events[i])) return i;   // lowest index first, as WaitForMultipleObjects
        }
        // Another thread took an auto-reset event first: wait on.
        if (timeoutMs != kInfinite && nowMs() >= deadline) return -1;
    }
}

uint64_t tickMs() { return nowMs(); }

void sleepMs(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void setThreadName(const char* name) {
    char shortName[16] = {};
    for (int i = 0; i < 15 && name[i]; ++i) shortName[i] = name[i];
    pthread_setname_np(pthread_self(), shortName);
}

void lowerThreadPriority() {
    // Linux threads have their own nice value: +5 is roughly THREAD_PRIORITY_BELOW_NORMAL.
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 5);
}

// ---- guarded copy out of a file mapping --------------------------------------------------------------------------

namespace {

thread_local sigjmp_buf* t_guard = nullptr;
struct sigaction g_previousBus{};

void onSigbus(int sig, siginfo_t* info, void* ctx) {
    if (t_guard) siglongjmp(*t_guard, 1);
    // Not ours: whatever handled it before (or the default action: terminate with a core dump).
    if (g_previousBus.sa_flags & SA_SIGINFO) {
        if (g_previousBus.sa_sigaction) return g_previousBus.sa_sigaction(sig, info, ctx);
    } else if (g_previousBus.sa_handler != SIG_IGN && g_previousBus.sa_handler != SIG_DFL && g_previousBus.sa_handler) {
        return g_previousBus.sa_handler(sig);
    }
    signal(SIGBUS, SIG_DFL);
    raise(SIGBUS);
}

void installSigbus() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa{};
        sa.sa_sigaction = onSigbus;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGBUS, &sa, &g_previousBus);
    });
}

} // namespace

bool guardedCopy(void* dst, const void* src, size_t n) {
    installSigbus();
    sigjmp_buf jb;
    if (sigsetjmp(jb, 1) != 0) {
        t_guard = nullptr;
        return false;
    }
    t_guard = &jb;
    std::memcpy(dst, src, n);
    t_guard = nullptr;
    return true;
}

} // namespace st::audio::plat
