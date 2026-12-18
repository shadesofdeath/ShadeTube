#include "core/Utf.h"

#include <windows.h>

namespace st {

std::wstring toWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string toUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring fromUtf16(std::u16string_view units) { return std::wstring(units.begin(), units.end()); }

// Casing follows the UI language (i18n::init): tr-TR maps i -> İ, en-US i -> I. Set once at startup.
static const wchar_t* g_caseLocale = L"tr-TR";
void setCaseLocale(const wchar_t* localeName) { g_caseLocale = localeName; }

static std::wstring mapCase(std::wstring_view s, DWORD flags) {
    if (s.empty()) return {};
    const int n = LCMapStringEx(g_caseLocale, flags | LCMAP_LINGUISTIC_CASING, s.data(), static_cast<int>(s.size()),
                                nullptr, 0, nullptr, nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    LCMapStringEx(g_caseLocale, flags | LCMAP_LINGUISTIC_CASING, s.data(), static_cast<int>(s.size()), out.data(), n,
                  nullptr, nullptr, 0);
    return out;
}

std::wstring toUpperTr(std::wstring_view s) { return mapCase(s, LCMAP_UPPERCASE); }
std::wstring toLowerTr(std::wstring_view s) { return mapCase(s, LCMAP_LOWERCASE); }

std::wstring toUpperData(std::wstring_view s) {
    // Catalog text (tags, genres) is mostly English: the UI language's rules would make "turkish" "TURKİSH". Turkish
    // letters in it mean Turkish text: then the Turkish rules.
    if (s.find_first_of(L"ğĞşŞıİçÇöÖüÜ") != std::wstring_view::npos) return toUpperTr(s);
    if (s.empty()) return {};
    const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, s.data(), static_cast<int>(s.size()), nullptr, 0,
                                nullptr, nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr,
                  nullptr, 0);
    return out;
}

std::wstring foldForSearch(std::wstring_view s) {
    std::wstring lower = mapCase(s, LCMAP_LOWERCASE);
    // Decompose, then drop combining marks (ü -> u, ş -> s). ı has no decomposition: map explicitly.
    const int n = NormalizeString(NormalizationKD, lower.c_str(), static_cast<int>(lower.size()), nullptr, 0);
    if (n <= 0) return lower;
    std::wstring decomposed(static_cast<size_t>(n), L'\0');
    const int m = NormalizeString(NormalizationKD, lower.c_str(), static_cast<int>(lower.size()), decomposed.data(), n);
    if (m <= 0) return lower;
    decomposed.resize(static_cast<size_t>(m));
    std::wstring out;
    out.reserve(decomposed.size());
    for (wchar_t c : decomposed) {
        if (c >= 0x0300 && c <= 0x036F) continue;
        out.push_back(c == L'ı' ? L'i' : c);
    }
    return out;
}

bool isAlnum(wchar_t c) { return IsCharAlphaNumericW(c) != FALSE; }

std::wstring toLowerSimple(std::wstring_view s) {
    std::wstring out(s);
    if (!out.empty()) CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

int compareText(std::wstring_view a, std::wstring_view b, bool digitsAsNumbers) {
    const DWORD flags = LINGUISTIC_IGNORECASE | (digitsAsNumbers ? SORT_DIGITSASNUMBERS : 0);
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, flags, a.data(), static_cast<int>(a.size()), b.data(),
                           static_cast<int>(b.size()), nullptr, nullptr, 0) -
           CSTR_EQUAL;
}

std::string sortKey(std::wstring_view s) {
    if (s.empty()) return {};
    const DWORD flags = LCMAP_SORTKEY | LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS;
    const int n = LCMapStringEx(LOCALE_NAME_USER_DEFAULT, flags, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr, 0);
    if (n <= 0) return toUtf8(foldForSearch(s));
    std::string key(static_cast<size_t>(n), '\0');   // LCMAP_SORTKEY writes bytes; the count is in bytes
    if (LCMapStringEx(LOCALE_NAME_USER_DEFAULT, flags, s.data(), static_cast<int>(s.size()), reinterpret_cast<LPWSTR>(key.data()), n,
                      nullptr, nullptr, 0) <= 0)
        return toUtf8(foldForSearch(s));
    while (!key.empty() && key.back() == '\0') key.pop_back();
    return key;
}

std::string fromCodePage(std::string_view bytes, unsigned codePage) {
    if (bytes.empty()) return {};
    const int n = MultiByteToWideChar(codePage, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(codePage, 0, bytes.data(), static_cast<int>(bytes.size()), w.data(), n);
    return toUtf8(w);
}

} // namespace st
