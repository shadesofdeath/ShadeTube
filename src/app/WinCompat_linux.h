#pragma once
// Linux: the few Win32 / MSVC CRT names the pages' dev switches, timers and date code use (GetEnvironmentVariableW,
// SetTimer / KillTimer, _wtoi, _wtof, localtime_s, Sleep), over POSIX and GLib, so those lines stay one source for
// both platforms (like SocketCompat_linux.h for the LAN code). Included instead of <windows.h> on Linux only.
// SetTimer runs on the UI thread's GLib main context (the window loop): a repeating timer until KillTimer, as on
// Windows; the callback gets the id SetTimer returned.
#ifndef _WIN32
#include "core/Utf.h"
#include "ui/Platform.h"

#include <glib.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <string>
#include <thread>

using DWORD = unsigned int;
using UINT_PTR = uintptr_t;
using HWND = void*;
using TIMERPROC = void (*)(HWND, UINT, UINT_PTR, DWORD);
#ifndef CALLBACK
#define CALLBACK
#endif
#ifndef MAX_PATH
#define MAX_PATH 4096
#endif

inline DWORD GetEnvironmentVariableW(const wchar_t* name, wchar_t* buf, DWORD size) {
    const char* v = std::getenv(st::toUtf8(name).c_str());
    if (!v || !*v) return 0;
    const std::wstring w = st::toWide(v);
    if (!buf || size <= w.size()) return static_cast<DWORD>(w.size() + 1);   // the size needed, as Windows
    std::wmemcpy(buf, w.c_str(), w.size() + 1);
    return static_cast<DWORD>(w.size());
}

inline DWORD GetEnvironmentVariableA(const char* name, char* buf, DWORD size) {
    const char* v = std::getenv(name);
    if (!v || !*v) return 0;
    const size_t n = std::strlen(v);
    if (!buf || size <= n) return static_cast<DWORD>(n + 1);
    std::memcpy(buf, v, n + 1);
    return static_cast<DWORD>(n);
}

inline int _wtoi(const wchar_t* s) { return static_cast<int>(std::wcstol(s, nullptr, 10)); }
// Numeric conversions only (%d, %f...): the _s forms differ from swscanf only for %s / %c / %[, which need sizes.
template <class... Args>
int swscanf_s(const wchar_t* s, const wchar_t* format, Args... args) {
    return std::swscanf(s, format, args...);
}
// The user's country as two letters (the territory of LC_ALL / LC_MESSAGES / LANG: "tr_TR.UTF-8" -> "TR"); 0 = none.
inline int GetUserDefaultGeoName(wchar_t* buf, int size) {
    for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char* v = std::getenv(var);
        if (!v || !*v) continue;
        const char* u = std::strchr(v, '_');
        if (!u || !u[1] || !u[2] || size < 3) return 0;
        buf[0] = static_cast<wchar_t>(u[1]);
        buf[1] = static_cast<wchar_t>(u[2]);
        buf[2] = 0;
        return 3;
    }
    return 0;
}
inline double _wtof(const wchar_t* s) { return std::wcstod(s, nullptr); }
inline int localtime_s(std::tm* out, const std::time_t* t) { return localtime_r(t, out) ? 0 : 1; }
inline void Sleep(DWORD ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// An `existing` timer id is replaced (Windows: the same timer gets the new period).
inline UINT_PTR SetTimer(HWND, UINT_PTR existing, UINT ms, TIMERPROC fn) {
    if (existing)
        if (GSource* old = g_main_context_find_source_by_id(nullptr, static_cast<guint>(existing))) g_source_destroy(old);
    struct Timer {
        TIMERPROC fn;
        guint id;
    };
    auto* t = new Timer{fn, 0};
    t->id = g_timeout_add_full(
        G_PRIORITY_DEFAULT, ms < 1 ? 1 : ms,
        [](gpointer p) -> gboolean {
            auto* t = static_cast<Timer*>(p);
            if (t->fn) t->fn(nullptr, 0x0113 /* WM_TIMER */, t->id, 0);
            return G_SOURCE_CONTINUE;
        },
        t, [](gpointer p) { delete static_cast<Timer*>(p); });
    return t->id;
}

inline bool KillTimer(HWND, UINT_PTR id) {
    if (!id) return false;
    GSource* s = g_main_context_find_source_by_id(nullptr, static_cast<guint>(id));
    if (!s) return false;
    g_source_destroy(s);
    return true;
}
#endif
