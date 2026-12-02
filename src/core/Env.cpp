#include "core/Env.h"

#ifdef _WIN32
#include "core/Utf.h"

#include <windows.h>
#else
#include <cstdlib>
#endif

namespace st {

std::string envVar(const char* name) {
#ifdef _WIN32
    const std::wstring wide = toWide(name);
    std::wstring value(64, L'\0');
    for (;;) {
        const DWORD n = GetEnvironmentVariableW(wide.c_str(), value.data(), static_cast<DWORD>(value.size()));
        if (n == 0) return {};
        if (n < value.size()) {
            value.resize(n);
            return toUtf8(value);
        }
        value.assign(n, L'\0');   // n: the size it needs, the terminator included
    }
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

} // namespace st
