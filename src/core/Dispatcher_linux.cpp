// Linux: the UI thread runs GLib's default main context (see Dispatcher.h for the contract).
#include "core/Dispatcher.h"

#include "core/Log.h"

#include <glib.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace st {

namespace {
std::atomic<std::thread::id> g_uiThread{};
std::atomic<bool> g_down{false};
std::mutex g_mutex;
std::vector<std::function<void()>> g_queue;
std::atomic<bool> g_signaled{false};

std::mutex g_timerMutex;
std::unordered_map<uint64_t, std::function<void()>> g_timers;
std::atomic<uint64_t> g_nextTimer{1};

void runSafely(std::function<void()>& fn, const char* what) {
    try {
        fn();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "{} threw: {}", what, e.what());
    } catch (...) {
        ST_LOG_ERROR("ui", "{} threw a non-standard exception", what);
    }
}

gboolean drain(gpointer) {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard lock(g_mutex);
        g_signaled = false;
        batch.swap(g_queue);
    }
    for (auto& fn : batch) runSafely(fn, "dispatched callback");
    return G_SOURCE_REMOVE;
}

gboolean fireTimer(gpointer data) {
    const auto id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data));
    std::function<void()> fn;
    {
        std::lock_guard lock(g_timerMutex);
        const auto it = g_timers.find(id);
        if (it == g_timers.end()) return G_SOURCE_REMOVE;   // cancelled
        fn = std::move(it->second);
        g_timers.erase(it);
    }
    runSafely(fn, "timer callback");
    return G_SOURCE_REMOVE;
}

void wake() {
    // One idle source drains the whole queue (coalesced, as the Windows message). The default context is thread-safe to
    // attach to; it runs once the UI thread's loop (GTK's, or pump()) iterates.
    if (!g_signaled.exchange(true)) g_idle_add_full(G_PRIORITY_DEFAULT, &drain, nullptr, nullptr);
}
} // namespace

void Dispatcher::init() {
    g_uiThread = std::this_thread::get_id();
    g_down = false;
    // Work posted before init() (none in the app; tests may) runs once the loop does.
    std::lock_guard lock(g_mutex);
    if (!g_queue.empty() && !g_signaled.exchange(true)) g_idle_add_full(G_PRIORITY_DEFAULT, &drain, nullptr, nullptr);
}

void Dispatcher::shutdown() {
    g_down = true;
    {
        std::lock_guard lock(g_timerMutex);
        g_timers.clear();
    }
    std::lock_guard lock(g_mutex);
    g_queue.clear();
}

bool Dispatcher::isUiThread() { return std::this_thread::get_id() == g_uiThread.load(); }

void Dispatcher::post(std::function<void()> fn) {
    if (g_down) return;   // as on Windows: after shutdown() nothing runs any more
    {
        std::lock_guard lock(g_mutex);
        g_queue.push_back(std::move(fn));
    }
    wake();
}

uint64_t Dispatcher::postDelayed(std::chrono::milliseconds delay, std::function<void()> fn) {
    if (g_down) return 0;
    const uint64_t id = g_nextTimer++;
    {
        std::lock_guard lock(g_timerMutex);
        g_timers.emplace(id, std::move(fn));
    }
    const auto ms = static_cast<guint>(std::clamp<long long>(delay.count(), 0, G_MAXUINT));
    g_timeout_add_full(G_PRIORITY_DEFAULT, ms, &fireTimer, reinterpret_cast<gpointer>(static_cast<uintptr_t>(id)), nullptr);
    return id;
}

void Dispatcher::cancelDelayed(uint64_t id) {
    if (!id) return;
    std::lock_guard lock(g_timerMutex);
    g_timers.erase(id);   // the GLib source still fires once and finds nothing
}

bool Dispatcher::pump(std::chrono::milliseconds timeout, const std::function<bool()>& until) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    GMainContext* ctx = g_main_context_default();
    for (;;) {
        while (g_main_context_iteration(ctx, FALSE)) {
        }
        if (until && until()) return true;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        // Block until a source is ready or at most 10 ms (a short timer wakes the blocking iteration).
        GSource* tick = g_timeout_source_new(static_cast<guint>(std::min<long long>(left, 10)));
        g_source_set_callback(tick, [](gpointer) -> gboolean { return G_SOURCE_REMOVE; }, nullptr, nullptr);
        g_source_attach(tick, ctx);
        g_main_context_iteration(ctx, TRUE);
        g_source_destroy(tick);
        g_source_unref(tick);
    }
}

} // namespace st
