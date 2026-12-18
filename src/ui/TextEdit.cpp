#include "ui/TextEdit.h"

#include "ui/Platform.h"

#if defined(ST_NATIVE_MAC)
#include <CoreFoundation/CoreFoundation.h>
#include <vector>
#elif !defined(_WIN32)
#include <glib.h>
#include <pango/pango.h>
#include <vector>
#endif

#include <algorithm>
#include <cstdint>
#include <cwctype>

namespace st::ui::textedit {

namespace {

// ---- Windows' ICU (icu.dll, Windows 10 1903+), loaded on first use ------------------------------------------------
#ifdef _WIN32
#define ST_ICU_CALL __cdecl
#else
#define ST_ICU_CALL
#endif
// Only the C API's grapheme iterator and the general category; declared here (the SDK's icu.h needs a newer target).
using UBreakIterator = void;
using IcuOpen = UBreakIterator*(ST_ICU_CALL*)(int type, const char* locale, const wchar_t* text, int32_t length, int* status);
using IcuSetText = void(ST_ICU_CALL*)(UBreakIterator*, const wchar_t* text, int32_t length, int* status);
using IcuMove = int32_t(ST_ICU_CALL*)(UBreakIterator*, int32_t offset);
using IcuIsBoundary = int8_t(ST_ICU_CALL*)(UBreakIterator*, int32_t offset);
using IcuClose = void(ST_ICU_CALL*)(UBreakIterator*);
using IcuCharType = int8_t(ST_ICU_CALL*)(int32_t c);
constexpr int kBreakCharacter = 0;   // UBRK_CHARACTER
constexpr int32_t kDone = -1;        // UBRK_DONE

struct Icu {
    IcuOpen open = nullptr;
    IcuSetText setText = nullptr;
    IcuMove following = nullptr, preceding = nullptr;
    IcuIsBoundary isBoundary = nullptr;
    IcuClose close = nullptr;
    IcuCharType charType = nullptr;
    bool ok = false;
};

const Icu& icu() {
    static const Icu api = [] {
        Icu a;
#ifndef _WIN32
        return a;   // Linux/macOS: no ICU DLL is loaded; OS segmentation answers instead (pangoStops below)
#else
        HMODULE m = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return a;
        auto get = [m](const char* name) { return reinterpret_cast<void*>(GetProcAddress(m, name)); };
        a.open = reinterpret_cast<IcuOpen>(get("ubrk_open"));
        a.setText = reinterpret_cast<IcuSetText>(get("ubrk_setText"));
        a.following = reinterpret_cast<IcuMove>(get("ubrk_following"));
        a.preceding = reinterpret_cast<IcuMove>(get("ubrk_preceding"));
        a.isBoundary = reinterpret_cast<IcuIsBoundary>(get("ubrk_isBoundary"));
        a.close = reinterpret_cast<IcuClose>(get("ubrk_close"));
        a.charType = reinterpret_cast<IcuCharType>(get("u_charType"));
        a.ok = a.open && a.setText && a.following && a.preceding && a.isBoundary && a.close && a.charType;
        return a;
#endif
    }();
    return api;
}

bool g_useIcu = true;

// One character iterator per thread (the UI thread in practice), pointed at the text of each call.
struct Iterator {
    UBreakIterator* bi = nullptr;
    ~Iterator() {
        if (bi) icu().close(bi);
    }
};

UBreakIterator* iteratorFor(std::wstring_view s) {
    if (!g_useIcu || !icu().ok || s.size() > 0x7FFFFFFF) return nullptr;
    thread_local Iterator it;
    int status = 0;
    if (!it.bi) {
        it.bi = icu().open(kBreakCharacter, "", nullptr, 0, &status);
        if (status > 0) it.bi = nullptr;
        if (!it.bi) return nullptr;
    }
    status = 0;
    icu().setText(it.bi, s.data(), static_cast<int32_t>(s.size()), &status);
    return status > 0 ? nullptr : it.bi;
}

#if defined(ST_NATIVE_MAC)
// ---- macOS: CoreFoundation UAX #29 grapheme cluster boundaries ----------------------------------------------------
const std::vector<char>* pangoStops(std::wstring_view s) {
    if (!g_useIcu || s.empty() || s.size() > 0x7FFFFFF) return nullptr;
    thread_local std::wstring text;
    thread_local std::vector<char> stops;
    if (text == s && stops.size() == s.size() + 1) return &stops;
    std::vector<UniChar> utf16;
    std::vector<size_t> u16To32;
    utf16.reserve(s.size());
    u16To32.reserve(s.size() + 1);
    for (size_t k = 0; k < s.size(); ++k) {
        uint32_t c = static_cast<uint32_t>(s[k]);
        if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
        if (c <= 0xFFFF) {
            utf16.push_back(static_cast<UniChar>(c));
            u16To32.push_back(k);
        } else {
            c -= 0x10000;
            utf16.push_back(static_cast<UniChar>(0xD800 | (c >> 10)));
            u16To32.push_back(k);
            utf16.push_back(static_cast<UniChar>(0xDC00 | (c & 0x3FF)));
            u16To32.push_back(k);
        }
    }
    stops.assign(s.size() + 1, 0);
    if (CFStringRef str = CFStringCreateWithCharactersNoCopy(
            kCFAllocatorDefault, utf16.data(), static_cast<CFIndex>(utf16.size()), kCFAllocatorNull)) {
        const CFIndex n16 = CFStringGetLength(str);
        CFIndex idx = 0;
        while (idx < n16) {
            const CFRange r = CFStringGetRangeOfComposedCharactersAtIndex(str, idx);
            if (r.location >= 0 && static_cast<size_t>(r.location) < u16To32.size())
                stops[u16To32[static_cast<size_t>(r.location)]] = 1;
            const CFIndex next = r.location + (r.length > 0 ? r.length : 1);
            idx = next > idx ? next : idx + 1;
        }
        CFRelease(str);
    }
    stops[0] = stops[s.size()] = 1;
    text.assign(s);
    return &stops;
}
#elif !defined(_WIN32)
// ---- Linux: Pango's cursor positions (GLib's UAX #29 grapheme rules) in place of ICU's iterator -----------------------
// wchar_t holds a code point here, so a string index is a code point index: Pango's attribute per character maps
// straight onto it. stops[i] = a caret may stand before s[i] (stops[size] = the end).
const std::vector<char>* pangoStops(std::wstring_view s) {
    if (!g_useIcu || s.empty() || s.size() > 0x7FFFFFF) return nullptr;
    thread_local std::wstring text;
    thread_local std::vector<char> stops;
    if (text == s && stops.size() == s.size() + 1) return &stops;
    std::string utf8;
    utf8.reserve(s.size() * 2);
    for (wchar_t wc : s) {
        uint32_t c = static_cast<uint32_t>(wc);
        if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;   // one character either way
        char b[6];
        utf8.append(b, static_cast<size_t>(g_unichar_to_utf8(c, b)));
    }
    std::vector<PangoLogAttr> attrs(s.size() + 1);
    pango_get_log_attrs(utf8.data(), static_cast<int>(utf8.size()), -1, pango_language_from_string("tr-tr"), attrs.data(),
                        static_cast<int>(attrs.size()));
    stops.assign(s.size() + 1, 0);
    for (size_t i = 0; i <= s.size(); ++i) stops[i] = attrs[i].is_cursor_position ? 1 : 0;
    stops[0] = stops[s.size()] = 1;
    text.assign(s);
    return &stops;
}
#endif

// ---- Built-in rules (a subset of UAX #29) ---------------------------------------------------------------------------
char32_t codePointAt(std::wstring_view s, size_t i, size_t* len) {
    const wchar_t c = s[i];
    if (IS_HIGH_SURROGATE(c) && i + 1 < s.size() && IS_LOW_SURROGATE(s[i + 1])) {
        *len = 2;
        return 0x10000 + ((static_cast<char32_t>(c) - 0xD800) << 10) + (static_cast<char32_t>(s[i + 1]) - 0xDC00);
    }
    *len = 1;
    return c;
}

bool inRange(char32_t c, char32_t a, char32_t b) { return c >= a && c <= b; }

// Emoji modifiers, variation selectors, tags, the keycap: part of the emoji before them.
bool emojiExtend(char32_t c) {
    return inRange(c, 0x1F3FB, 0x1F3FF) || inRange(c, 0xFE00, 0xFE0F) || inRange(c, 0xE0100, 0xE01EF) ||
           inRange(c, 0xE0020, 0xE007F) || c == 0x20E3;
}

bool combiningMark(char32_t c) {
    if (emojiExtend(c)) return false;
    if (g_useIcu && icu().ok) {
        const int8_t t = icu().charType(static_cast<int32_t>(c));
        return t == 6 || t == 7 || t == 8;   // U_NON_SPACING_MARK, U_ENCLOSING_MARK, U_COMBINING_SPACING_MARK
    }
    if (inRange(c, 0x0300, 0x036F) || inRange(c, 0x1AB0, 0x1AFF) || inRange(c, 0x1DC0, 0x1DFF) ||
        inRange(c, 0x20D0, 0x20FF) || inRange(c, 0xFE20, 0xFE2F) || inRange(c, 0xFF9E, 0xFF9F))
        return true;
    if (c > 0xFFFF) return false;
#ifdef _WIN32
    const wchar_t w = static_cast<wchar_t>(c);
    WORD type = 0;
    return GetStringTypeW(CT_CTYPE3, &w, 1, &type) && (type & (C3_NONSPACING | C3_VOWELMARK)) != 0;
#elif defined(ST_NATIVE_MAC)
    static const CFCharacterSetRef nonBase = CFCharacterSetGetPredefined(kCFCharacterSetNonBase);
    return CFCharacterSetIsLongCharacterMember(nonBase, static_cast<UTF32Char>(c)) != FALSE;
#else
    return g_unichar_ismark(static_cast<gunichar>(c)) != FALSE;
#endif
}

bool extend(char32_t c) { return emojiExtend(c) || c == 0x200C || combiningMark(c); }

bool regionalIndicator(char32_t c) { return inRange(c, 0x1F1E6, 0x1F1FF); }

// Extended_Pictographic, roughly: the emoji blocks.
bool pictographic(char32_t c) {
    return inRange(c, 0x1F000, 0x1FAFF) || inRange(c, 0x2600, 0x27BF) || inRange(c, 0x2300, 0x23FF) ||
           inRange(c, 0x2B00, 0x2BFF) || c == 0x00A9 || c == 0x00AE || c == 0x203C || c == 0x2049 || c == 0x2122;
}

enum class Jamo { None, L, V, T, LV, LVT };
Jamo jamo(char32_t c) {
    if (inRange(c, 0x1100, 0x115F) || inRange(c, 0xA960, 0xA97C)) return Jamo::L;
    if (inRange(c, 0x1160, 0x11A7) || inRange(c, 0xD7B0, 0xD7C6)) return Jamo::V;
    if (inRange(c, 0x11A8, 0x11FF) || inRange(c, 0xD7CB, 0xD7FB)) return Jamo::T;
    if (inRange(c, 0xAC00, 0xD7A3)) return (c - 0xAC00) % 28 == 0 ? Jamo::LV : Jamo::LVT;
    return Jamo::None;
}

bool hangulJoins(Jamo a, Jamo b) {
    if (a == Jamo::L) return b == Jamo::L || b == Jamo::V || b == Jamo::LV || b == Jamo::LVT;
    if (a == Jamo::LV || a == Jamo::V) return b == Jamo::V || b == Jamo::T;
    if (a == Jamo::LVT || a == Jamo::T) return b == Jamo::T;
    return false;
}

// The end of the cluster that starts at i.
size_t clusterEnd(std::wstring_view s, size_t i) {
    const size_t n = s.size();
    if (i >= n) return n;
    size_t len = 0;
    char32_t prev = codePointAt(s, i, &len);
    if (prev == L'\r') return i + 1 < n && s[i + 1] == L'\n' ? i + 2 : i + 1;
    size_t j = i + len;
    const bool emoji = pictographic(prev);
    int regional = regionalIndicator(prev) ? 1 : 0;
    while (j < n) {
        const char32_t cur = codePointAt(s, j, &len);
        bool joins = false;
        if (extend(cur) || cur == 0x200D) joins = true;                                  // GB9: x (Extend | ZWJ)
        else if (prev == 0x200D && emoji && pictographic(cur)) joins = true;              // GB11: emoji ZWJ x emoji
        else if (regionalIndicator(prev) && regionalIndicator(cur) && regional % 2 == 1) joins = true;   // GB12/13
        else if (hangulJoins(jamo(prev), jamo(cur))) joins = true;                        // GB6-8
        if (!joins) break;
        if (regionalIndicator(cur)) ++regional;
        prev = cur;
        j += len;
    }
    return j;
}

size_t fallbackPrev(std::wstring_view s, size_t i) {
    size_t b = 0;
    while (b < s.size()) {
        const size_t next = clusterEnd(s, b);
        if (next >= i) break;
        b = next;
    }
    return b;
}

size_t fallbackSnap(std::wstring_view s, size_t i) {
    if (i >= s.size()) return s.size();
    size_t b = 0;
    while (true) {
        const size_t next = clusterEnd(s, b);
        if (next > i) return b;
        b = next;
    }
}

} // namespace

void useIcu(bool on) { g_useIcu = on; }
#ifdef _WIN32
bool icuAvailable() { return icu().ok; }
#else
bool icuAvailable() { return true; }   // OS segmentation (the "ICU" path of useIcu)
#endif

size_t nextStop(std::wstring_view s, size_t i) {
    if (i >= s.size()) return s.size();
#ifndef _WIN32
    if (const auto* stops = pangoStops(s)) {
        size_t j = i + 1;
        while (j < s.size() && !(*stops)[j]) ++j;
        return j;
    }
#endif
    if (auto* bi = iteratorFor(s)) {
        const int32_t r = icu().following(bi, static_cast<int32_t>(i));
        return r == kDone ? s.size() : static_cast<size_t>(r);
    }
    return clusterEnd(s, fallbackSnap(s, i));
}

size_t prevStop(std::wstring_view s, size_t i) {
    if (i == 0) return 0;
    i = std::min(i, s.size());
    if (const size_t start = snapStop(s, i); start < i) return start;   // inside a cluster: its start
#ifndef _WIN32
    if (const auto* stops = pangoStops(s)) {
        size_t j = i - 1;
        while (j > 0 && !(*stops)[j]) --j;
        return j;
    }
#endif
    if (auto* bi = iteratorFor(s)) {
        const int32_t r = icu().preceding(bi, static_cast<int32_t>(i));
        return r == kDone ? 0 : static_cast<size_t>(r);
    }
    return fallbackPrev(s, i);
}

size_t snapStop(std::wstring_view s, size_t i) {
    if (i >= s.size()) return s.size();
    if (i == 0) return 0;
#ifndef _WIN32
    if (const auto* stops = pangoStops(s)) {
        while (i > 0 && !(*stops)[i]) --i;
        return i;
    }
#endif
    if (auto* bi = iteratorFor(s)) {
        // ICU moves an offset between a surrogate pair's halves to the pair's start before it answers (isBoundary would
        // say yes for the start): never a stop.
        if (IS_LOW_SURROGATE(s[i]) && IS_HIGH_SURROGATE(s[i - 1])) --i;
        if (icu().isBoundary(bi, static_cast<int32_t>(i))) return i;
        const int32_t r = icu().preceding(bi, static_cast<int32_t>(i));
        return r == kDone ? 0 : static_cast<size_t>(r);
    }
    return fallbackSnap(s, i);
}

size_t backspaceFrom(std::wstring_view s, size_t i) {
    i = snapStop(s, i);
    if (i == 0) return 0;
    const size_t start = prevStop(s, i);
    // The cluster's last code point: a combining mark after something else comes off alone.
    size_t last = i - 1;
    if (last > start && IS_LOW_SURROGATE(s[last]) && IS_HIGH_SURROGATE(s[last - 1])) --last;
    if (last > start) {
        size_t len = 0;
        if (combiningMark(codePointAt(s, last, &len))) return last;
    }
    return start;
}

size_t wordLeft(std::wstring_view s, size_t i) {
    i = std::min(i, s.size());
    while (i > 0 && std::iswspace(s[i - 1])) --i;
    while (i > 0 && !std::iswspace(s[i - 1])) --i;
    return i;
}

size_t wordRight(std::wstring_view s, size_t i) {
    while (i < s.size() && !std::iswspace(s[i])) ++i;
    while (i < s.size() && std::iswspace(s[i])) ++i;
    return std::min(i, s.size());
}

// ---------------------------------------------------------------------------------------------------

void History::record(const EditState& before, Kind kind, size_t caretAfter, double nowMs, bool wordStart) {
    const bool continues = open_ && kind != Kind::Other && kind == kind_ && before.caret == caret_ &&
                           before.anchor == before.caret && nowMs - at_ <= kGroupMs && !wordStart && !undo_.empty();
    if (!continues) {
        undo_.push_back(before);
        if (undo_.size() > kMaxSteps) undo_.erase(undo_.begin());
    }
    redo_.clear();
    kind_ = kind;
    caret_ = caretAfter;
    at_ = nowMs;
    open_ = kind != Kind::Other;
}

bool History::undo(EditState& current) {
    if (undo_.empty()) return false;
    redo_.push_back(std::move(current));
    current = std::move(undo_.back());
    undo_.pop_back();
    open_ = false;
    return true;
}

bool History::redo(EditState& current) {
    if (redo_.empty()) return false;
    undo_.push_back(std::move(current));
    current = std::move(redo_.back());
    redo_.pop_back();
    open_ = false;
    return true;
}

void History::clear() {
    undo_.clear();
    redo_.clear();
    open_ = false;
}

} // namespace st::ui::textedit
