#include "core/Dispatcher.h"

#include "core/Log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace st {

namespace {
constexpr UINT WM_ST_DISPATCH = WM_APP + 1;
HWND g_hwnd = nullptr;
DWORD g_uiThread = 0;
std::mutex g_mutex;
std::vector<std::function<void()>> g_queue;
std::atomic<bool> g_signaled{false};

// postDelayed(): a one-shot SetTimer on the message window per closure (the id is the timer id).
constexpr UINT WM_ST_TIMER_SET = WM_APP + 2;   // wParam = id, lParam = ms (SetTimer must run on the window's thread)
std::mutex g_timerMutex;
std::unordered_map<uint64_t, std::function<void()>> g_timers;
std::atomic<uint64_t> g_nextTimer{1};

void drain() {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard lock(g_mutex);
        g_signaled = false;
        batch.swap(g_queue);
    }
    for (auto& fn : batch) {
        try {
            fn();
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "dispatched callback threw: {}", e.what());
        }
    }
}

void fireTimer(uint64_t id) {
    KillTimer(g_hwnd, static_cast<UINT_PTR>(id));
    std::function<void()> fn;
    {
        std::lock_guard lock(g_timerMutex);
        const auto it = g_timers.find(id);
        if (it == g_timers.end()) return;
        fn = std::move(it->second);
        g_timers.erase(it);
    }
    try {
        fn();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "timer callback threw: {}", e.what());
    }
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ST_DISPATCH) {
        drain();
        return 0;
    }
    if (msg == WM_ST_TIMER_SET) {
        SetTimer(hwnd, static_cast<UINT_PTR>(wp), static_cast<UINT>(lp), nullptr);
        return 0;
    }
    if (msg == WM_TIMER) {
        fireTimer(static_cast<uint64_t>(wp));
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

void Dispatcher::init() {
    g_uiThread = GetCurrentThreadId();
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = &wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ShadeTube.Dispatcher";
    RegisterClassExW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
}

void Dispatcher::shutdown() {
    if (g_hwnd) DestroyWindow(g_hwnd);
    g_hwnd = nullptr;
    {
        std::lock_guard lock(g_timerMutex);
        g_timers.clear();
    }
    std::lock_guard lock(g_mutex);
    g_queue.clear();
}

bool Dispatcher::isUiThread() { return GetCurrentThreadId() == g_uiThread; }

void Dispatcher::post(std::function<void()> fn) {
    {
        std::lock_guard lock(g_mutex);
        g_queue.push_back(std::move(fn));
    }
    // Coalesce wake-ups: one pending message is enough to drain the whole queue.
    if (!g_signaled.exchange(true) && g_hwnd) PostMessageW(g_hwnd, WM_ST_DISPATCH, 0, 0);
}

uint64_t Dispatcher::postDelayed(std::chrono::milliseconds delay, std::function<void()> fn) {
    if (!g_hwnd) return 0;
    const uint64_t id = g_nextTimer++;
    {
        std::lock_guard lock(g_timerMutex);
        g_timers.emplace(id, std::move(fn));
    }
    const auto ms = static_cast<LPARAM>(std::max<long long>(USER_TIMER_MINIMUM, delay.count()));
    if (isUiThread()) SetTimer(g_hwnd, static_cast<UINT_PTR>(id), static_cast<UINT>(ms), nullptr);
    else PostMessageW(g_hwnd, WM_ST_TIMER_SET, static_cast<WPARAM>(id), ms);
    return id;
}

void Dispatcher::cancelDelayed(uint64_t id) {
    if (!id) return;
    std::lock_guard lock(g_timerMutex);
    g_timers.erase(id);   // the timer itself fires once more and finds nothing (fireTimer kills it)
}

bool Dispatcher::pump(std::chrono::milliseconds timeout, const std::function<bool()>& until) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        if (until && until()) return true;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(std::min<long long>(left, 10)), QS_ALLINPUT);
    }
}

} // namespace st
