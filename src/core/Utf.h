#pragma once
// UTF-8 <-> UTF-16 conversion. All model strings are UTF-8; convert only at Win32/DirectWrite edges.
#include <string>
#include <string_view>

namespace st {

std::wstring toWide(std::string_view utf8);
std::string toUtf8(std::wstring_view wide);
// UTF-16 code units (text decoded from UTF-16 bytes: BOM files, ID3, feeds) as a wstring: the same units on Windows;
// on Linux (UTF-32 wchar_t) surrogate pairs joined into code points, a lone surrogate U+FFFD.
std::wstring fromUtf16(std::u16string_view units);

// Locale-aware (tr-TR) case mapping: i -> İ, ı -> I. Used for mono uppercase labels.
std::wstring toUpperTr(std::wstring_view s);
std::wstring toLowerTr(std::wstring_view s);
// Uppercase for catalog text in mono labels (tags, genres): invariant rules ("turkish rock" -> "TURKISH ROCK", not
// "TURKİSH"), the Turkish ones when the text has Turkish letters.
std::wstring toUpperData(std::wstring_view s);

// Accent/case-insensitive fold used for local filtering ("sürüş" matches "SURUS").
std::wstring foldForSearch(std::wstring_view s);

// Letters and digits of any script (IsCharAlphaNumericW; Linux: GLib's Unicode data).
bool isAlnum(wchar_t c);
// Lower case by Unicode's simple mappings, no language rules: "İ" -> "i" (CharLowerBuffW; Linux: GLib).
std::wstring toLowerSimple(std::wstring_view s);
// Equal ignoring case by the simple upper-case mappings, no language rules (CompareStringOrdinal(..., TRUE)).
bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b);
// Order for sorting names in the user's language, ignoring case; with digitsAsNumbers "Mix 2" comes before "Mix 10".
// Windows: CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE [| SORT_DIGITSASNUMBERS]); Linux: GLib's
// collation keys (the process locale's LC_COLLATE) of the case-folded text. <0, 0, >0.
int compareText(std::wstring_view a, std::wstring_view b, bool digitsAsNumbers = false);
// A key that orders bytewise like compareText(a, b, true) (LCMapStringEx LCMAP_SORTKEY; Linux: GLib).
std::string sortKey(std::wstring_view s);
// 8-bit text in a Windows code page (1252, 1254, 28591...; 0 = the PC's ANSI code page) as UTF-8. Linux has no ANSI
// code page: the one Windows has for the UI language stands in (Turkish 1254, Russian / Ukrainian 1251, Japanese 932,
// Korean 949, the others 1252). A byte the code page doesn't define becomes U+FFFD there.
std::string fromCodePage(std::string_view bytes, unsigned codePage);

} // namespace st
