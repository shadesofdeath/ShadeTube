// Windows: DPAPI, user scope (see Secret.h).
#include "core/Secret.h"

#include "core/Log.h"

#include <windows.h>
// <windows.h> must precede <wincrypt.h>
#include <wincrypt.h>

#pragma comment(lib, "crypt32.lib")

namespace st::secret {

std::optional<std::string> protect(std::string_view plain, std::wstring_view description) {
    DATA_BLOB in{static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    const std::wstring desc(description);
    if (!CryptProtectData(&in, desc.c_str(), nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        ST_LOG_WARN("secret", "CryptProtectData failed: {}", GetLastError());
        return std::nullopt;
    }
    std::string blob(reinterpret_cast<const char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return blob;
}

std::optional<std::string> unprotect(std::string_view blob) {
    DATA_BLOB in{static_cast<DWORD>(blob.size()), reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()))};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        ST_LOG_WARN("secret", "CryptUnprotectData failed: {}", GetLastError());
        return std::nullopt;
    }
    std::string plain(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plain;
}

void useDerivedKeyOnly(bool) {}

} // namespace st::secret
