// macOS UTF-8 <-> UTF-32 (std::wstring) and CoreFoundation / Foundation Unicode rules.
#include "core/Utf.h"

#include "core/I18n.h"

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <string>

static_assert(sizeof(wchar_t) == 4, "Utf_mac.mm expects a 32-bit wchar_t");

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
        int len = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        char32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) len = 2, cp = c & 0x1F;
        else if (c == 0xE0) len = 3, cp = c & 0x0F, lo = 0xA0;
        else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) len = 3, cp = c & 0x0F;
        else if (c == 0xED) len = 3, cp = c & 0x0F, hi = 0x9F;
        else if (c == 0xF0) len = 4, cp = c & 0x07, lo = 0x90;
        else if (c >= 0xF1 && c <= 0xF3) len = 4, cp = c & 0x07;
        else if (c == 0xF4) len = 4, cp = c & 0x07, hi = 0x8F;
        if (len == 0) {
            out.push_back(L'\uFFFD');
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
        if (j < static_cast<size_t>(len)) {
            out.push_back(L'\uFFFD');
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

static const wchar_t* g_caseLocale = L"tr-TR";
void setCaseLocale(const wchar_t* localeName) { g_caseLocale = localeName; }

namespace {

NSString* ns(std::wstring_view s) {
    const std::string utf8 = toUtf8(s);
    return [[NSString alloc] initWithBytes:utf8.data() length:utf8.size() encoding:NSUTF8StringEncoding] ?: @"";
}

std::wstring wide(NSString* s) {
    if (!s) return {};
    const char* p = s.UTF8String;
    return p ? toWide(p) : std::wstring{};
}

bool turkic(const wchar_t* locale) {
    return locale && (std::wcsncmp(locale, L"tr", 2) == 0 || std::wcsncmp(locale, L"az", 2) == 0) &&
           (locale[2] == 0 || locale[2] == L'-');
}

bool hasTurkish(std::wstring_view s) {
    for (const wchar_t c : s)
        if (c == 0x0130 || c == 0x0131 || c == 0x011E || c == 0x011F || c == 0x015E || c == 0x015F) return true;
    return false;
}

std::wstring mapSimple(std::wstring_view s, bool upper, bool tr) {
    @autoreleasepool {
        NSMutableString* ms = [ns(s) mutableCopy];
        if (tr) {
            NSLocale* trLocale = [NSLocale localeWithLocaleIdentifier:@"tr_TR"];
            NSString* mapped = upper ? [ms uppercaseStringWithLocale:trLocale] : [ms lowercaseStringWithLocale:trLocale];
            return wide(mapped);
        }
        NSString* mapped = upper ? [ms uppercaseString] : [ms lowercaseString];
        return wide(mapped);
    }
}

} // namespace

std::wstring toUpperTr(std::wstring_view s) { return mapSimple(s, true, turkic(g_caseLocale)); }
std::wstring toLowerTr(std::wstring_view s) { return mapSimple(s, false, turkic(g_caseLocale)); }
std::wstring toUpperData(std::wstring_view s) { return mapSimple(s, true, hasTurkish(s)); }

std::wstring foldForSearch(std::wstring_view s) {
    @autoreleasepool {
        NSString* folded = [ns(s) stringByFoldingWithOptions:(NSCaseInsensitiveSearch | NSDiacriticInsensitiveSearch)
                                                      locale:[NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"]];
        std::wstring w = wide(folded);
        for (wchar_t& c : w) {
            if (c == 0x0131) c = L'i';
        }
        return w;
    }
}

bool isAlnum(wchar_t c) {
    @autoreleasepool {
        const uint32_t cp = static_cast<uint32_t>(c);
        return [[NSCharacterSet alphanumericCharacterSet] longCharacterIsMember:cp];
    }
}

std::wstring toLowerSimple(std::wstring_view s) { return mapSimple(s, false, false); }

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    @autoreleasepool {
        return [ns(a) caseInsensitiveCompare:ns(b)] == NSOrderedSame;
    }
}

int compareText(std::wstring_view a, std::wstring_view b, bool digitsAsNumbers) {
    @autoreleasepool {
        NSStringCompareOptions opts = NSCaseInsensitiveSearch;
        if (digitsAsNumbers) opts |= NSNumericSearch;
        const NSComparisonResult r = [ns(a) compare:ns(b) options:opts range:NSMakeRange(0, ns(a).length)
                                             locale:[NSLocale currentLocale]];
        return r == NSOrderedAscending ? -1 : r == NSOrderedDescending ? 1 : 0;
    }
}

std::string sortKey(std::wstring_view s) {
    return toUtf8(foldForSearch(s));
}

std::string fromCodePage(std::string_view bytes, unsigned codePage) {
    @autoreleasepool {
        if (bytes.empty()) return {};
        if (codePage == 0) {
            const std::string lang = i18n::current().code;
            if (lang == "tr") codePage = 1254;
            else if (lang == "ru" || lang == "uk") codePage = 1251;
            else if (lang == "ja") codePage = 932;
            else if (lang == "ko") codePage = 949;
            else codePage = 1252;
        }
        CFStringEncoding cfEnc = CFStringConvertWindowsCodepageToEncoding(codePage);
        if (cfEnc == kCFStringEncodingInvalidId) cfEnc = kCFStringEncodingWindowsLatin1;
        NSStringEncoding nsEnc = CFStringConvertEncodingToNSStringEncoding(cfEnc);
        NSString* str = [[NSString alloc] initWithBytes:bytes.data() length:bytes.size() encoding:nsEnc];
        if (!str) return {};
        const char* utf8 = str.UTF8String;
        return utf8 ? std::string(utf8) : std::string{};
    }
}

} // namespace st
