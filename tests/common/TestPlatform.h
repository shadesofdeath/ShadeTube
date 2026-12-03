#pragma once
// The few Windows API names the developer test programs use, on Linux (tests only, never the app): the process id,
// ticks, Sleep, the console code page, the temp folder, the exe's path, environment variables, wide numbers, _wfopen
// and SetEnvironmentVariableW on a path's c_str() (char-based here), and pumpUiQueue() for what Windows tests do with
// PeekMessage (core/Dispatcher's posts and timers run on GLib's default main context). On Windows this is just
// <windows.h>. A test whose entry point is wmain defines ST_TEST_WMAIN before including this: on Linux main() then
// passes the arguments on as wide strings (UTF-8 -> UTF-32).
#ifdef _WIN32
#include <windows.h>
#else
#include "core/Utf.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include <glib.h>
#include <time.h>
#include <unistd.h>

using DWORD = unsigned long;   // as on Windows (printf %lu)
using ULONGLONG = unsigned long long;   // as on Windows (printf %llu)
#ifndef MAX_PATH
#define MAX_PATH 4096
#endif
#ifndef CP_UTF8
#define CP_UTF8 65001
#endif

inline DWORD GetCurrentProcessId() { return static_cast<DWORD>(getpid()); }
inline ULONGLONG GetTickCount64() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<ULONGLONG>(ts.tv_sec) * 1000 + static_cast<ULONGLONG>(ts.tv_nsec) / 1'000'000;
}
inline DWORD GetTickCount() { return static_cast<DWORD>(GetTickCount64()); }
inline void Sleep(DWORD ms) {
    timespec ts{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1'000'000};
    while (nanosleep(&ts, &ts) != 0) {}
}
inline int SetConsoleOutputCP(unsigned) { return 1; }
// The legacy code page Windows would use: 1254 for a Turkish locale, else 1252 (audio/LiveParsers decides so on Linux).
inline unsigned GetACP() {
    for (const char* var : {"LC_ALL", "LC_CTYPE", "LANG"}) {
        const char* v = std::getenv(var);
        if (v && *v) return v[0] == 't' && v[1] == 'r' ? 1254u : 1252u;
    }
    return 1252u;
}
inline double _wtof(const wchar_t* s) { return std::wcstod(s, nullptr); }
inline int _wtoi(const wchar_t* s) { return static_cast<int>(std::wcstol(s, nullptr, 10)); }

// The temp folder with a trailing separator, like GetTempPathW.
inline DWORD GetTempPathW(DWORD size, wchar_t* buffer) {
    std::wstring p = st::toWide(std::filesystem::temp_directory_path().string());
    if (p.empty() || p.back() != L'/') p += L'/';
    if (p.size() + 1 > size) return static_cast<DWORD>(p.size() + 1);
    std::wcscpy(buffer, p.c_str());
    return static_cast<DWORD>(p.size());
}
// The running program's path (/proc/self/exe), like GetModuleFileNameW(nullptr, ...).
inline DWORD GetModuleFileNameW(void*, wchar_t* buffer, DWORD size) {
    std::error_code ec;
    const std::wstring p = st::toWide(std::filesystem::read_symlink("/proc/self/exe", ec).string());
    if (ec || !size) return 0;
    const size_t n = std::min<size_t>(p.size(), size - 1);
    std::wmemcpy(buffer, p.c_str(), n);
    buffer[n] = 0;
    return static_cast<DWORD>(n);
}
inline DWORD GetEnvironmentVariableA(const char* name, char* buffer, DWORD size) {
    const char* v = std::getenv(name);
    if (!v) return 0;
    const size_t n = std::strlen(v);
    if (!buffer || n + 1 > size) return static_cast<DWORD>(n + 1);
    std::memcpy(buffer, v, n + 1);
    return static_cast<DWORD>(n);
}
inline int SetEnvironmentVariableW(const wchar_t* name, const wchar_t* value) {
    const std::string n = st::toUtf8(name);
    return value ? setenv(n.c_str(), st::toUtf8(value).c_str(), 1) == 0 : unsetenv(n.c_str()) == 0;
}
// A path's c_str() as the value (Windows: wchar_t, here char).
inline int SetEnvironmentVariableW(const wchar_t* name, const char* value) { return setenv(st::toUtf8(name).c_str(), value, 1) == 0; }
inline FILE* _wfopen(const char* path, const wchar_t* mode) {
    std::string m;
    for (const wchar_t* c = mode; *c; ++c) m.push_back(static_cast<char>(*c));
    return std::fopen(path, m.c_str());
}
// Runs what is queued for the UI thread, then waits up to `waitMs` (MsgWaitForMultipleObjects + PeekMessage's place).
inline void pumpUiQueue(unsigned waitMs) {
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
    if (waitMs) Sleep(waitMs);
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
}
inline DWORD GetEnvironmentVariableW(const wchar_t* name, wchar_t* buffer, DWORD size) {
    const char* v = std::getenv(st::toUtf8(name).c_str());
    if (!v) return 0;
    const std::wstring w = st::toWide(v);
    if (!buffer || w.size() + 1 > size) return static_cast<DWORD>(w.size() + 1);
    std::wcscpy(buffer, w.c_str());
    return static_cast<DWORD>(w.size());
}

#ifdef ST_TEST_WMAIN
int wmain(int argc, wchar_t** argv);
int main(int argc, char** argv) {
    std::vector<std::wstring> args;
    for (int i = 0; i < argc; ++i) args.push_back(st::toWide(argv[i]));
    std::vector<wchar_t*> ptrs;
    for (auto& a : args) ptrs.push_back(a.data());
    ptrs.push_back(nullptr);
    return wmain(argc, ptrs.data());
}
#endif
#endif
