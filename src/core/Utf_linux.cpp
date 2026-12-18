// Linux: wchar_t is 32-bit, so std::wstring holds UTF-32 code points (no surrogates). Conversion is done here (invalid
// UTF-8 becomes U+FFFD per maximal subpart, as MultiByteToWideChar does without MB_ERR_INVALID_CHARS); case mapping and
// normalization come from GLib (locale-independent: the Turkish dotted / dotless i rules are applied here explicitly,
// as LCMapStringEx(tr-TR, LCMAP_LINGUISTIC_CASING) does on Windows).
#include "core/Utf.h"

#include "core/I18n.h"

#include <glib.h>

#include <cerrno>
#include <cstring>
#include <cwchar>
#include <string>

static_assert(sizeof(wchar_t) == 4, "Utf_linux.cpp expects a 32-bit wchar_t");

namespace st {

std::wstring toWide(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            out.push_back(static_cast<wchar_t>(c));
            ++i;
            continue;
        }
        // Lead byte: the sequence length and the valid range of the second byte (Unicode Table 3-7).
        int len = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        char32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) len = 2, cp = c & 0x1F;
        else if (c == 0xE0) len = 3, cp = c & 0x0F, lo = 0xA0;
        else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) len = 3, cp = c & 0x0F;
        else if (c == 0xED) len = 3, cp = c & 0x0F, hi = 0x9F;   // no surrogates
        else if (c == 0xF0) len = 4, cp = c & 0x07, lo = 0x90;
        else if (c >= 0xF1 && c <= 0xF3) len = 4, cp = c & 0x07;
        else if (c == 0xF4) len = 4, cp = c & 0x07, hi = 0x8F;
        if (len == 0) {   // not a lead byte
            out.push_back(L'�');
            ++i;
            continue;
        }
        size_t j = 1;
        for (; j < static_cast<size_t>(len); ++j) {
            if (i + j >= n) break;
            const unsigned char b = p[i + j];
            if (j == 1 ? (b < lo || b > hi) : (b < 0x80 || b > 0xBF)) break;
            cp = (cp << 6) | (b & 0x3F);
        }
        if (j < static_cast<size_t>(len)) {   // truncated / invalid: one U+FFFD for the maximal subpart
            out.push_back(L'�');
            i += j;
            continue;
        }
        out.push_back(static_cast<wchar_t>(cp));
        i += static_cast<size_t>(len);
    }
    return out;
}

std::string toUtf8(std::wstring_view w) {
    std::string out;
    out.reserve(w.size() + w.size() / 2);
    for (const wchar_t wc : w) {
        auto cp = static_cast<char32_t>(wc);
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::wstring fromUtf16(std::u16string_view u) {
    std::wstring out;
    out.reserve(u.size());
    for (size_t i = 0; i < u.size(); ++i) {
        const char16_t c = u[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            out.push_back(static_cast<wchar_t>(0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00)));
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            out.push_back(L'\uFFFD');
        } else {
            out.push_back(static_cast<wchar_t>(c));
        }
    }
    return out;
}

// Casing follows the UI language (i18n::init): tr-TR maps i -> İ, en-US i -> I. Set once at startup.
static const wchar_t* g_caseLocale = L"tr-TR";
void setCaseLocale(const wchar_t* localeName) { g_caseLocale = localeName; }

namespace {

bool turkic(const wchar_t* locale) {
    return locale && (std::wcsncmp(locale, L"tr", 2) == 0 || std::wcsncmp(locale, L"az", 2) == 0) &&
           (locale[2] == 0 || locale[2] == L'-');
}

// Simple (1:1) case mapping per code point, as LCMapStringEx does (no ß -> SS, the length never changes).
std::wstring mapCase(std::wstring_view s, bool upper, bool turkish) {
    std::wstring out(s);
    for (auto& c : out) {
        if (turkish) {
            if (upper && c == L'i') { c = L'İ'; continue; }    // i -> İ
            if (!upper && c == L'I') { c = L'ı'; continue; }   // I -> ı
            if (!upper && c == L'İ') { c = L'i'; continue; }   // İ -> i
        }
        const auto u = static_cast<gunichar>(c);
        c = static_cast<wchar_t>(upper ? g_unichar_toupper(u) : g_unichar_tolower(u));
    }
    // Outside Turkish, İ lowercases to plain i (Windows' linguistic casing does the same), ı uppercases to I.
    return out;
}

} // namespace

std::wstring toUpperTr(std::wstring_view s) { return mapCase(s, true, turkic(g_caseLocale)); }
std::wstring toLowerTr(std::wstring_view s) { return mapCase(s, false, turkic(g_caseLocale)); }

std::wstring toUpperData(std::wstring_view s) {
    // Catalog text (tags, genres) is mostly English: the UI language's rules would make "turkish" "TURKİSH". Turkish
    // letters in it mean Turkish text: then the Turkish rules.
    if (s.find_first_of(L"ğĞşŞıİçÇöÖüÜ") != std::wstring_view::npos) return toUpperTr(s);
    return mapCase(s, true, false);
}

std::wstring foldForSearch(std::wstring_view s) {
    const std::wstring lower = mapCase(s, false, turkic(g_caseLocale));
    // Decompose (NFKD), then drop combining marks (ü -> u, ş -> s). ı has no decomposition: map explicitly.
    const std::string utf8 = toUtf8(lower);
    gchar* nfkd = g_utf8_normalize(utf8.data(), static_cast<gssize>(utf8.size()), G_NORMALIZE_ALL);
    if (!nfkd) return lower;
    const std::wstring decomposed = toWide(nfkd);
    g_free(nfkd);
    std::wstring out;
    out.reserve(decomposed.size());
    for (wchar_t c : decomposed) {
        if (c >= 0x0300 && c <= 0x036F) continue;
        out.push_back(c == L'ı' ? L'i' : c);
    }
    return out;
}

bool isAlnum(wchar_t c) { return g_unichar_isalnum(static_cast<gunichar>(c)) != FALSE; }

std::wstring toLowerSimple(std::wstring_view s) { return mapCase(s, false, false); }

namespace {
// Upper case as CompareStringOrdinal's table has it: the simple mapping, except that dotless ı and long ſ stay
// themselves (Windows maps no other letter onto ASCII I / S), so "ısık" and "isik" differ there.
gunichar ordinalUpper(wchar_t c) {
    if (c == 0x0131 || c == 0x017F) return static_cast<gunichar>(c);
    return g_unichar_toupper(static_cast<gunichar>(c));
}
} // namespace

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i] && ordinalUpper(a[i]) != ordinalUpper(b[i])) return false;
    return true;
}

namespace {

// GLib's collation key of the case-folded text: by numbers ("2" < "10") or plain.
std::string collationKey(std::wstring_view s, bool digitsAsNumbers) {
    if (s.empty()) return {};
    const std::string utf8 = toUtf8(s);
    gchar* folded = g_utf8_casefold(utf8.data(), static_cast<gssize>(utf8.size()));
    if (!folded) return utf8;
    gchar* key = digitsAsNumbers ? g_utf8_collate_key_for_filename(folded, -1) : g_utf8_collate_key(folded, -1);
    g_free(folded);
    if (!key) return utf8;
    std::string out(key);
    g_free(key);
    return out;
}

} // namespace

int compareText(std::wstring_view a, std::wstring_view b, bool digitsAsNumbers) {
    const int c = collationKey(a, digitsAsNumbers).compare(collationKey(b, digitsAsNumbers));
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

std::string sortKey(std::wstring_view s) { return collationKey(s, true); }

std::string fromCodePage(std::string_view bytes, unsigned codePage) {
    if (bytes.empty()) return {};
    if (codePage == 0) {   // the ANSI code page Windows has for the UI language
        const std::string_view lang = i18n::current().code;
        codePage = lang == "tr" ? 1254 : lang == "ru" || lang == "uk" ? 1251 : lang == "ja" ? 932 : lang == "ko" ? 949 : lang == "zh" ? 936 : 1252;
    }
    if (codePage == 65001) return toUtf8(toWide(bytes));
    std::wstring out;
    out.reserve(bytes.size());
    if (codePage == 28591) {   // ISO-8859-1: the bytes are the code points
        for (const char c : bytes) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
        return toUtf8(out);
    }
    if (codePage == 1252) {   // Windows-1252: 0x80..0x9F per its table, the five holes kept as C1 controls like Windows
        static constexpr char16_t kHigh[32] = {0x20AC, 0x81,   0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                               0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D,   0x017D, 0x8F,
                                               0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                               0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D,   0x017E, 0x0178};
        for (const char ch : bytes) {
            const auto c = static_cast<unsigned char>(ch);
            out.push_back(c >= 0x80 && c <= 0x9F ? static_cast<wchar_t>(kHigh[c - 0x80]) : static_cast<wchar_t>(c));
        }
        return toUtf8(out);
    }
    // Others through iconv ("CP1254", "CP932"...): a byte it refuses becomes U+FFFD and the conversion goes on.
    const std::string name = "CP" + std::to_string(codePage);
    GIConv cd = g_iconv_open("UTF-8", name.c_str());
    if (cd == reinterpret_cast<GIConv>(-1)) return toUtf8(toWide(bytes));   // unknown here: read as UTF-8
    std::string result;
    result.reserve(bytes.size() * 2);
    gchar* in = const_cast<gchar*>(bytes.data());
    gsize inLeft = bytes.size();
    char buf[1024];
    while (inLeft > 0) {
        gchar* outp = buf;
        gsize outLeft = sizeof buf;
        const gsize r = g_iconv(cd, &in, &inLeft, &outp, &outLeft);
        result.append(buf, static_cast<size_t>(outp - buf));
        if (r != static_cast<gsize>(-1)) break;
        if (errno == E2BIG) continue;
        result += "\xEF\xBF\xBD";   // EILSEQ / EINVAL: U+FFFD for the byte, then on
        ++in;
        --inLeft;
        g_iconv(cd, nullptr, nullptr, nullptr, nullptr);
    }
    g_iconv_close(cd);
    return result;
}

} // namespace st
