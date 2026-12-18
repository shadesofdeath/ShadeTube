// macOS: the UI thread runs the Cocoa/CoreFoundation main run loop and GCD main queue.
#include "core/Dispatcher.h"

#include "core/Log.h"

#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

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

void drain() {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard lock(g_mutex);
        g_signaled = false;
        batch.swap(g_queue);
    }
    for (auto& fn : batch) runSafely(fn, "dispatched callback");
}

void wake() {
    if (!g_signaled.exchange(true)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            drain();
        });
    }
}

} // namespace

void Dispatcher::init() {
    g_uiThread = std::this_thread::get_id();
    g_down = false;
    std::lock_guard lock(g_mutex);
    if (!g_queue.empty() && !g_signaled.exchange(true)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            drain();
        });
    }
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

bool Dispatcher::isUiThread() {
    return pthread_main_np() != 0 || std::this_thread::get_id() == g_uiThread.load();
}

void Dispatcher::post(std::function<void()> fn) {
    if (g_down) return;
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
    const int64_t ns = std::max<int64_t>(0, delay.count()) * NSEC_PER_MSEC;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ns), dispatch_get_main_queue(), ^{
        if (g_down) return;
        std::function<void()> cb;
        {
            std::lock_guard lock(g_timerMutex);
            const auto it = g_timers.find(id);
            if (it == g_timers.end()) return;
            cb = std::move(it->second);
            g_timers.erase(it);
        }
        runSafely(cb, "timer callback");
    });
    return id;
}

void Dispatcher::cancelDelayed(uint64_t id) {
    if (!id) return;
    std::lock_guard lock(g_timerMutex);
    g_timers.erase(id);
}

bool Dispatcher::pump(std::chrono::milliseconds timeout, const std::function<bool()>& until) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        drain();
        while (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true) == kCFRunLoopRunHandledSource) {
            drain();
        }
        if (until && until()) return true;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        const double step = std::min<double>(static_cast<double>(left) / 1000.0, 0.01);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, step, true);
    }
}

} // namespace st
