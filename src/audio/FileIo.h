#pragma once
// stdio with 64-bit offsets and the platform's path type (UTF-16 on Windows, bytes on Linux), for st_audio's file
// readers (tags, ReplayGain). No Windows headers.
#include "core/Utf.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

namespace st::audio::plat {

// A wide path as a filesystem path. Linux: through UTF-8 explicitly (libstdc++ converts a std::wstring with the "C"
// locale's codecvt, which throws on anything outside ASCII).
inline std::filesystem::path fsPath(const std::wstring& path) {
#ifdef _WIN32
    return std::filesystem::path(path);
#else
    return std::filesystem::path(st::toUtf8(path));
#endif
}

// stdio with 64-bit offsets and the platform's path type (UTF-16 on Windows, bytes on Linux).
inline FILE* openFile(const std::filesystem::path& path, const char* mode) {
#ifdef _WIN32
    wchar_t m[8] = {};
    for (int i = 0; i < 7 && mode[i]; ++i) m[i] = static_cast<wchar_t>(mode[i]);
    return _wfopen(path.c_str(), m);
#else
    return std::fopen(path.c_str(), mode);
#endif
}
inline int seekFile(FILE* f, int64_t offset, int whence) {
#ifdef _WIN32
    return _fseeki64(f, offset, whence);
#else
    return fseeko(f, static_cast<off_t>(offset), whence);
#endif
}
inline int64_t tellFile(FILE* f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return static_cast<int64_t>(ftello(f));
#endif
}

} // namespace st::audio::plat
