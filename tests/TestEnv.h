#pragma once
// Small portable helpers for the test programs (Windows / Linux): a UTF-8 console, the process id and temp folder,
// environment variables, the executable's folder, the UI thread's queue, files with wide paths. Include it instead of
// <windows.h> (on Windows it includes that, so a test's remaining Windows-only parts still compile).
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>   // args(): link shell32 where it is used
#else
#include <glib.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <iterator>
#endif

namespace st::testenv {

inline void utf8Console() {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
}

inline unsigned long pid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

inline std::filesystem::path tempDir() {
#ifdef _WIN32
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    return std::filesystem::path(tmp);
#else
    return std::filesystem::temp_directory_path();
#endif
}

// The variable as the app reads it (core/Env: the Windows environment block; Linux: the C environment).
inline void setEnv(const char* name, const std::filesystem::path& value) {
#ifdef _WIN32
    SetEnvironmentVariableW(std::filesystem::path(name).c_str(), value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

inline bool hasEnv(const char* name) {
#ifdef _WIN32
    return GetEnvironmentVariableW(std::filesystem::path(name).c_str(), nullptr, 0) != 0;
#else
    const char* v = std::getenv(name);
    return v && *v;
#endif
}

inline std::filesystem::path exePath() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return std::filesystem::path(exe);
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec);
#endif
}

// Runs what is queued for the UI thread (core/Dispatcher's posts and timers) without waiting.
inline void pumpUi() {
#ifdef _WIN32
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
#else
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
#endif
}

// Milliseconds of a monotonic clock (GetTickCount64's stand-in).
inline unsigned long long tickMs() {
    return static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void sleepMs(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    ::usleep(static_cast<useconds_t>(ms) * 1000);
#endif
}

// The command line as UTF-8, the program first (Windows: char** argv is in the ANSI code page, "Şımarık" would not
// survive it; Linux: argv is UTF-8 already).
inline std::vector<std::string> args() {
    std::vector<std::string> out;
#ifdef _WIN32
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 0; wargv && i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        out.push_back(std::move(s));
    }
    LocalFree(wargv);
#else
    std::ifstream f("/proc/self/cmdline", std::ios::binary);
    const std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    for (size_t at = 0; at < all.size();) {
        size_t end = all.find('\0', at);
        if (end == std::string::npos) end = all.size();
        out.push_back(all.substr(at, end - at));
        at = end + 1;
    }
#endif
    return out;
}

inline FILE* openFile(const std::filesystem::path& p, const char* mode) {
#ifdef _WIN32
    return _wfopen(p.c_str(), std::filesystem::path(mode).c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}

} // namespace st::testenv
