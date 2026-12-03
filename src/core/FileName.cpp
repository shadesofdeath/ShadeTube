#include "core/FileName.h"

#include "core/Utf.h"

#include <cstdint>
#include <cwchar>
#include <cwctype>

namespace st {

#ifdef _WIN32
namespace {

bool isHigh(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool isLow(wchar_t c) { return c >= 0xDC00 && c <= 0xDFFF; }

// Windows' reserved device names, compared with the part before the first dot (trailing spaces ignored).
bool reservedBase(std::wstring_view name) {
    std::wstring base(name.substr(0, name.find(L'.')));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (auto& c : base) c = static_cast<wchar_t>(std::towupper(c));
    static constexpr std::wstring_view kNames[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
    for (const auto r : kNames)
        if (base == r) return true;
    if (base.size() == 4 && (base.starts_with(L"COM") || base.starts_with(L"LPT"))) {
        const wchar_t d = base[3];
        return (d >= L'0' && d <= L'9') || d == L'¹' || d == L'²' || d == L'³';   // COM0-9, COM¹²³
    }
    return false;
}

} // namespace
#endif

#ifndef _WIN32
// Linux: the file system refuses only "/" and NUL, but the names follow Windows' rules too (portable names), so a
// library on an exFAT / NTFS / FAT drive or a Samba share works and moves between the two systems under the same
// names: the characters Windows refuses and control characters become "_" (tabs / line breaks a space), runs of spaces
// one space; the cut counts UTF-16 units as Windows does (an emoji is two, never split); then leading spaces and
// trailing spaces / dots go. Device names (CON, NUL...) stay ordinary names here. Linux only: a leading "." becomes "_"
// (it would hide the file or folder), and at most 200 UTF-8 bytes (NAME_MAX is 255 bytes; the rest is room for an
// extension or a ".part" suffix).
std::wstring sanitizeFileName(std::wstring_view name, size_t maxChars) {
    std::wstring w;
    w.reserve(name.size());
    for (wchar_t c : name) {
        if (c == L'\t' || c == L'\n' || c == L'\r' || c == L'\v' || c == L'\f') c = L' ';
        else if (c < 32 || c == 127 || std::wcschr(L"\\/:*?\"<>|", c) || (c >= 0xD800 && c <= 0xDFFF) ||
                 static_cast<uint32_t>(c) > 0x10FFFF)
            c = L'_';
        if (c == L' ' && (w.empty() || w.back() == L' ')) continue;   // no leading / repeated spaces
        w += c;
    }
    if (maxChars < 1) maxChars = 1;
    size_t units = 0, bytes = 0;   // UTF-16 units (Windows' count) and UTF-8 bytes: the first limit reached cuts
    for (size_t i = 0; i < w.size(); ++i) {
        const auto c = static_cast<uint32_t>(w[i]);
        units += c > 0xFFFF ? 2 : 1;
        bytes += c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (units > maxChars || bytes > 200) {
            w.resize(i);
            break;
        }
    }
    while (!w.empty() && (w.back() == L' ' || w.back() == L'.')) w.pop_back();
    if (!w.empty() && w.front() == L'.') w.front() = L'_';
    if (w.empty()) w = L"_";
    return w;
}
#else
std::wstring sanitizeFileName(std::wstring_view name, size_t maxChars) {
    std::wstring w;
    w.reserve(name.size());
    for (size_t i = 0; i < name.size(); ++i) {
        wchar_t c = name[i];
        if (c == L'\t' || c == L'\n' || c == L'\r' || c == L'\v' || c == L'\f') c = L' ';
        else if (c < 32 || c == 127 || std::wcschr(L"\\/:*?\"<>|", c)) c = L'_';
        else if (isHigh(c) && i + 1 < name.size() && isLow(name[i + 1])) {   // a whole pair
            w += c;
            w += name[++i];
            continue;
        } else if (isHigh(c) || isLow(c)) {
            c = L'_';
        }
        if (c == L' ' && (w.empty() || w.back() == L' ')) continue;   // no leading / repeated spaces
        w += c;
    }
    if (maxChars < 1) maxChars = 1;
    if (w.size() > maxChars) {
        w.resize(maxChars);
        if (isHigh(w.back())) w.pop_back();   // never half a pair
    }
    while (!w.empty() && (w.back() == L' ' || w.back() == L'.')) w.pop_back();
    if (reservedBase(w)) {
        w.insert(w.begin(), L'_');
        if (w.size() > maxChars && maxChars > 1) {   // keep the limit ("CON.<long text>")
            w.resize(maxChars);
            if (isHigh(w.back())) w.pop_back();
            while (!w.empty() && (w.back() == L' ' || w.back() == L'.')) w.pop_back();
        }
    }
    if (w.empty()) w = L"_";
    return w;
}
#endif

std::wstring sanitizeFileName(std::string_view utf8, size_t maxChars) { return sanitizeFileName(toWide(utf8), maxChars); }

} // namespace st
