#pragma once
// Marshals work onto the UI thread. Everything that touches widgets / the drawing backend MUST run on the UI thread.
//
// Windows: the UI thread owns a message-only window; post() pushes a closure and wakes the message loop (one pending
// message drains the whole queue).
//
// Linux (the contract the other modules build on): the UI thread runs GLib's DEFAULT main context (GTK's main loop runs
// it; GTK must be initialised on that thread). init() records the calling thread as the UI thread. post() is callable
// from any thread: it queues the closure and wakes the default context with one idle source (g_idle_add_full at
// G_PRIORITY_DEFAULT on the default context; coalesced like the Windows message), so closures run in posting order,
// inside the GLib loop, on the UI thread. isUiThread() compares threads. Timers on the UI thread: postDelayed() (a
// g_timeout_add_full source). Code that needs the loop itself (GTK widgets, GDBus, GNetworkMonitor...) uses the default
// context (g_main_context_default()) directly - never a private context on the UI thread.
//
// Test programs without a window loop call pump() to run what was posted (Windows: the thread's message queue; Linux:
// iterations of the default main context).
#include <chrono>
#include <cstdint>
#include <functional>

#ifdef _WIN32
// Transitional: many Windows sources get <windows.h> through core/Async.h -> here. Nothing in this header needs it;
// new code includes <windows.h> itself (and Linux never sees it).
#include <windows.h>
#endif

namespace st {

class Dispatcher {
public:
    // Makes the calling thread "the UI thread" (Windows: creates the message-only window on it).
    static void init();
    static void shutdown();

    static void post(std::function<void()> fn);
    static bool isUiThread();

    // Runs `fn` on the UI thread after `delay` (once). The id cancels it (cancelDelayed) until it has run; 0 = not
    // scheduled (shut down). Any thread.
    static uint64_t postDelayed(std::chrono::milliseconds delay, std::function<void()> fn);
    static void cancelDelayed(uint64_t id);

    // UI thread, programs without their own loop (tests): dispatches pending work (posted closures, timers, Windows
    // messages / GLib sources) until `until` returns true or `timeout` passes; true = `until` was met. With no
    // `until` it runs for the whole timeout.
    static bool pump(std::chrono::milliseconds timeout, const std::function<bool()>& until = {});
};

} // namespace st
