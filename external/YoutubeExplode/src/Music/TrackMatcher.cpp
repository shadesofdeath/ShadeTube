#include <YoutubeExplode/Exceptions.hpp>
#include <YoutubeExplode/Music/TrackMatcher.hpp>

#include "../Utils/StringUtils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <set>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#else
#include <glib.h>
#endif

namespace YoutubeExplode::Music {

using namespace YoutubeExplode::detail;

namespace {

// ---- Text normalization -------------------------------------------------------------------------

/// Letters that have no decomposition into a base letter and marks, spelled the way their plain-ASCII spellings write
/// them: Turkish dotless / dotted i, German sharp s, Nordic / Old English ligatures and letters, Vietnamese / Croatian
/// d with stroke, Polish l with stroke, Maltese h, Sami t; Greek final sigma as sigma.
const wchar_t* spelledOut(wchar_t c) {
    switch (c) {
    case 0x0130: case 0x0131: return L"i";                             // İ ı
    case 0x00DF: case 0x1E9E: return L"ss";                            // ß ẞ
    case 0x00C6: case 0x00E6: return L"ae";                            // Æ æ
    case 0x0152: case 0x0153: return L"oe";                            // Œ œ
    case 0x00D8: case 0x00F8: return L"o";                             // Ø ø
    case 0x0110: case 0x0111: case 0x00D0: case 0x00F0: return L"d";   // Đ đ Ð ð
    case 0x0141: case 0x0142: return L"l";                             // Ł ł
    case 0x00DE: case 0x00FE: return L"th";                            // Þ þ
    case 0x0126: case 0x0127: return L"h";                             // Ħ ħ
    case 0x0166: case 0x0167: return L"t";                             // Ŧ ŧ
    case 0x03C2: return L"\x03C3";                                     // ς -> σ
    default: return nullptr;
    }
}

/// Diacritics of Latin, Greek and Cyrillic letters (accents, cedillas, ogoneks, the Vietnamese horn and dot below, the
/// short i's breve...). Other scripts' marks (Devanagari vowel signs, kana voicing) are part of their letters and stay.
bool diacritic(wchar_t c) {
    return (c >= 0x0300 && c <= 0x036F) || (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF) ||
           (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE20 && c <= 0xFE2F);
}

#ifdef _WIN32

std::wstring widen(std::string_view s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(std::max(n, 0)), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(std::wstring_view w) {
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(std::max(n, 0)), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

/// `s` in Unicode normalization form `form`; unchanged when Windows can't (invalid UTF-16).
std::wstring normalizedForm(const std::wstring& s, NORM_FORM form) {
    if (s.empty())
        return s;
    int size = NormalizeString(form, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    for (int attempt = 0; attempt < 4 && size > 0; ++attempt) {
        std::wstring out(static_cast<std::size_t>(size), L'\0');
        const int got = NormalizeString(form, s.c_str(), static_cast<int>(s.size()), out.data(), size);
        if (got > 0) {
            out.resize(static_cast<std::size_t>(got));
            return out;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER)
            break;
        size = -got;   // the size Windows asks for
    }
    return s;
}

/// Lower case without accents, punctuation as spaces (see TrackMatcher::normalize). ASCII-only text takes a short cut.
std::string foldText(std::string_view s) {
    if (std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
        return std::string(s);   // normalizeText() lower-cases ASCII and drops its punctuation
    // Compatibility decomposition: accented letters split into base + marks, full-width / ligature / superscript forms
    // become their plain letters (which may be capitals: "Ｌｏｖｅ" -> "Love", so the lower-casing comes after). The
    // trade and service mark signs would turn into letters glued to the word before them ("Song™" -> "SongTM"): spaces.
    std::wstring wide = widen(s);
    for (wchar_t& c : wide)
        if (c == 0x2122 || c == 0x2120)
            c = L' ';
    const std::wstring decomposed = normalizedForm(wide, NormalizationKD);
    std::wstring bare;
    bare.reserve(decomposed.size());
    for (const wchar_t c : decomposed) {
        if (diacritic(c))
            continue;
        if (const wchar_t* spelled = spelledOut(c))
            bare += spelled;
        else
            bare += c;
    }
    // Lower case by Unicode's rules, not a language's (no Turkish "I" -> "ı").
    if (!bare.empty()) {
        const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, bare.c_str(), static_cast<int>(bare.size()),
                                    nullptr, 0, nullptr, nullptr, 0);
        if (n > 0) {
            std::wstring lower(static_cast<std::size_t>(n), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, bare.c_str(), static_cast<int>(bare.size()),
                              lower.data(), n, nullptr, nullptr, 0) > 0)
                bare.swap(lower);
        }
    }
    // Composed again: Hangul syllables and kana with their voicing marks come back as single characters.
    std::wstring text = normalizedForm(bare, NormalizationC);
    // Punctuation and symbols of every script separate words ("’", "–", "«»", "¿", "・", "、"...). Surrogate pairs
    // (emoji, rare ideographs) stay as they are.
    if (!text.empty()) {
        std::vector<WORD> type1(text.size()), type3(text.size());
        if (GetStringTypeW(CT_CTYPE1, text.c_str(), static_cast<int>(text.size()), type1.data()) &&
            GetStringTypeW(CT_CTYPE3, text.c_str(), static_cast<int>(text.size()), type3.data())) {
            constexpr WORD kLetter3 = C3_ALPHA | C3_NONSPACING | C3_DIACRITIC | C3_VOWELMARK | C3_IDEOGRAPH | C3_KATAKANA | C3_HIRAGANA;
            for (std::size_t i = 0; i < text.size(); ++i) {
                const wchar_t c = text[i];
                if (c >= 0xD800 && c <= 0xDFFF)
                    continue;
                // Kana punctuation ("・") is also flagged as kana: punctuation wins over the script flags.
                const bool letter = (type1[i] & (C1_ALPHA | C1_DIGIT)) ||
                                    ((type3[i] & kLetter3) && !(type1[i] & (C1_PUNCT | C1_SPACE | C1_CNTRL)));
                if (!letter)
                    text[i] = L' ';
            }
        }
    }
    return narrow(text);
}

#elif defined(__APPLE__)

std::u32string decodeUtf8Lossy(std::string_view s) {
    std::u32string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 < 0x80) {
            out.push_back(c0);
            ++i;
            continue;
        }
        char32_t cp = 0;
        std::size_t need = 0;
        char32_t minCp = 0;
        if ((c0 & 0xE0) == 0xC0) { cp = c0 & 0x1F; need = 2; minCp = 0x80; }
        else if ((c0 & 0xF0) == 0xE0) { cp = c0 & 0x0F; need = 3; minCp = 0x800; }
        else if ((c0 & 0xF8) == 0xF0) { cp = c0 & 0x07; need = 4; minCp = 0x10000; }
        else { out.push_back(0xFFFD); ++i; continue; }

        if (i + need > s.size()) { out.push_back(0xFFFD); ++i; continue; }
        bool ok = true;
        for (std::size_t k = 1; k < need; ++k) {
            const unsigned char ck = static_cast<unsigned char>(s[i + k]);
            if ((ck & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (ck & 0x3F);
        }
        if (!ok || cp < minCp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        out.push_back(cp);
        i += need;
    }
    return out;
}

std::string encodeUtf8(const std::u32string& u) {
    std::string out;
    out.reserve(u.size() * 2);
    for (char32_t cp : u) {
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

std::u32string cfTransformU32(const std::u32string& in, CFStringNormalizationForm form, bool lower) {
    if (in.empty()) return {};
    std::vector<UniChar> u16;
    u16.reserve(in.size() * 2);
    for (char32_t cp : in) {
        if (cp <= 0xFFFF) {
            u16.push_back(static_cast<UniChar>(cp));
        } else {
            cp -= 0x10000;
            u16.push_back(static_cast<UniChar>(0xD800 + (cp >> 10)));
            u16.push_back(static_cast<UniChar>(0xDC00 + (cp & 0x3FF)));
        }
    }
    CFMutableStringRef mut = CFStringCreateMutable(kCFAllocatorDefault, 0);
    CFStringAppendCharacters(mut, u16.data(), static_cast<CFIndex>(u16.size()));
    if (lower) {
        CFStringLowercase(mut, nullptr);
    } else {
        CFStringNormalize(mut, form);
    }
    const CFIndex outLen = CFStringGetLength(mut);
    std::vector<UniChar> out16(static_cast<std::size_t>(outLen));
    if (outLen > 0) {
        CFStringGetCharacters(mut, CFRangeMake(0, outLen), out16.data());
    }
    CFRelease(mut);

    std::u32string out;
    out.reserve(out16.size());
    for (std::size_t i = 0; i < out16.size(); ++i) {
        const UniChar hi = out16[i];
        if (hi >= 0xD800 && hi <= 0xDBFF && i + 1 < out16.size()) {
            const UniChar lo = out16[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                out.push_back(0x10000 + ((static_cast<char32_t>(hi - 0xD800) << 10) | (lo - 0xDC00)));
                ++i;
                continue;
            }
        }
        out.push_back(hi);
    }
    return out;
}

bool wordChar(char32_t c) {
    const UTF32Char uc = static_cast<UTF32Char>(c);
    const bool ok = CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetAlphaNumeric), uc) ||
                    CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetNonBase), uc);
    if (!ok) return false;
    return !CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetPunctuation), uc) &&
           !CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetSymbol), uc) &&
           !CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetWhitespaceAndNewline), uc) &&
           !CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetControl), uc);
}

std::string foldText(std::string_view s) {
    if (std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
        return std::string(s);
    std::u32string wide = decodeUtf8Lossy(s);
    for (char32_t& c : wide)
        if (c == 0x2122 || c == 0x2120)
            c = U' ';
    const std::u32string decomposed = cfTransformU32(wide, kCFStringNormalizationFormKD, false);
    std::u32string bare;
    bare.reserve(decomposed.size());
    for (const char32_t c : decomposed) {
        if (c <= 0xFFFF && diacritic(static_cast<wchar_t>(c)))
            continue;
        if (const wchar_t* spelled = c <= 0xFFFF ? spelledOut(static_cast<wchar_t>(c)) : nullptr) {
            for (const wchar_t* p = spelled; *p; ++p)
                bare += static_cast<char32_t>(*p);
        } else {
            bare.push_back(c);
        }
    }
    bare = cfTransformU32(bare, kCFStringNormalizationFormD, true);
    std::u32string text = cfTransformU32(bare, kCFStringNormalizationFormC, false);
    for (char32_t& c : text)
        if (c <= 0xFFFF && !wordChar(c))
            c = U' ';
    return encodeUtf8(text);
}

#else

// Linux: the same steps on GLib's Unicode tables (code points: wchar_t is UTF-32 here).
std::string normalizedForm(const std::string& s, GNormalizeMode mode) {
    gchar* out = g_utf8_normalize(s.data(), static_cast<gssize>(s.size()), mode);
    if (!out)
        return s;
    std::string r(out);
    g_free(out);
    return r;
}

std::u32string codePoints(const std::string& s) {
    glong n = 0;
    gunichar* u = g_utf8_to_ucs4_fast(s.data(), static_cast<glong>(s.size()), &n);
    std::u32string out(reinterpret_cast<const char32_t*>(u), static_cast<std::size_t>(n));
    g_free(u);
    return out;
}

std::string utf8(const std::u32string& u) {
    glong n = 0;
    gchar* s = g_ucs4_to_utf8(reinterpret_cast<const gunichar*>(u.data()), static_cast<glong>(u.size()), nullptr, &n, nullptr);
    std::string out = s ? std::string(s, static_cast<std::size_t>(n)) : std::string();
    g_free(s);
    return out;
}

/// A letter, mark or digit of any script (punctuation, symbols, spaces and controls separate words).
bool wordChar(char32_t c) {
    switch (g_unichar_type(static_cast<gunichar>(c))) {
    case G_UNICODE_LOWERCASE_LETTER:
    case G_UNICODE_UPPERCASE_LETTER:
    case G_UNICODE_TITLECASE_LETTER:
    case G_UNICODE_MODIFIER_LETTER:
    case G_UNICODE_OTHER_LETTER:
    case G_UNICODE_NON_SPACING_MARK:
    case G_UNICODE_SPACING_MARK:
    case G_UNICODE_ENCLOSING_MARK:
    case G_UNICODE_DECIMAL_NUMBER:
    case G_UNICODE_LETTER_NUMBER:
    case G_UNICODE_OTHER_NUMBER:
        return true;
    default:
        return false;
    }
}

/// Lower case without accents, punctuation as spaces (see the Windows version above for each step).
std::string foldText(std::string_view s) {
    if (std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
        return std::string(s);
    std::string valid(s);
    if (!g_utf8_validate(valid.data(), static_cast<gssize>(valid.size()), nullptr)) {   // as Windows: U+FFFD
        gchar* fixed = g_utf8_make_valid(valid.data(), static_cast<gssize>(valid.size()));
        valid = fixed;
        g_free(fixed);
    }
    std::u32string wide = codePoints(valid);
    for (char32_t& c : wide)
        if (c == 0x2122 || c == 0x2120)
            c = U' ';
    const std::u32string decomposed = codePoints(normalizedForm(utf8(wide), G_NORMALIZE_NFKD));
    std::u32string bare;
    bare.reserve(decomposed.size());
    for (const char32_t c : decomposed) {
        if (c <= 0xFFFF && diacritic(static_cast<wchar_t>(c)))
            continue;
        if (const wchar_t* spelled = c <= 0xFFFF ? spelledOut(static_cast<wchar_t>(c)) : nullptr)
            for (const wchar_t* p = spelled; *p; ++p)
                bare += static_cast<char32_t>(*p);
        else
            bare += static_cast<char32_t>(g_unichar_tolower(static_cast<gunichar>(c)));   // Unicode's rules, no locale
    }
    std::u32string text = codePoints(normalizedForm(utf8(bare), G_NORMALIZE_NFC));
    for (char32_t& c : text)
        if (c <= 0xFFFF && !wordChar(c))   // beyond the BMP (emoji, rare ideographs): kept, as on Windows
            c = U' ';
    return utf8(text);
}

#endif

/// Lower-cases ASCII, turns ASCII punctuation into spaces and collapses whitespace, after foldText() did the same for
/// the rest of Unicode (and took the accents off). Non-ASCII bytes left (UTF-8 letters such as 日 or ж) belong to words.
std::string normalizeText(std::string_view text) {
    const std::string s = foldText(text);
    std::string out;
    out.reserve(s.size());
    bool space = true;
    for (unsigned char c : s) {
        const bool word = c >= 0x80 || isAsciiAlnum(static_cast<char>(c));
        if (word) {
            out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
            space = false;
        } else if (!space) {
            out += ' ';
            space = true;
        }
    }
    if (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

std::vector<std::string> tokens(std::string_view s) {
    std::vector<std::string> result;
    for (auto& t : split(normalizeText(s), ' '))
        if (!t.empty())
            result.push_back(std::move(t));
    return result;
}

std::string compact(std::string_view s) { return replaceAll(normalizeText(s), " ", ""); }

/// Whether `phrase` (normalized) occurs as whole words in `text` (normalized).
bool containsPhrase(const std::string& text, const std::string& phrase) {
    return (" " + text + " ").find(" " + phrase + " ") != std::string::npos;
}

/// Title without decorations: "Around the World (feat. X) [Remastered] - Radio Edit" -> "Around the World".
std::string coreTitle(const std::string& title) {
    std::string out;
    int depth = 0;
    for (char c : title) {
        if (c == '(' || c == '[') { ++depth; continue; }
        if (c == ')' || c == ']') { if (depth > 0) --depth; continue; }
        if (depth == 0) out += c;
    }
    // " - Remastered 2011", " - Radio Edit", " - From \"Movie\""
    auto dash = out.find(" - ");
    if (dash != std::string::npos && dash > 0)
        out.resize(dash);
    // "Song feat. Someone" / "Song ft. Someone"
    const auto lower = toLower(out);
    for (const char* marker : {" feat. ", " feat ", " ft. ", " ft ", " featuring "}) {
        auto pos = lower.find(marker);
        if (pos != std::string::npos) {
            out.resize(pos);
            break;
        }
    }
    auto trimmed = trim(out);
    return trimmed.empty() ? trim(title) : trimmed;
}

/// What coreTitle() drops: the bracketed parts and what follows " - " ("Kygo Remix", "Remastered 2011", "feat. X").
std::vector<std::string> titleDecorations(const std::string& title) {
    std::vector<std::string> parts;
    std::string outside, inner;
    int depth = 0;
    for (char c : title) {
        if (c == '(' || c == '[') {
            if (depth++ > 0) inner += c;
            continue;
        }
        if (c == ')' || c == ']') {
            if (depth == 0) continue;
            if (--depth == 0) {
                parts.push_back(trim(inner));
                inner.clear();
            } else {
                inner += c;
            }
            continue;
        }
        (depth > 0 ? inner : outside) += c;
    }
    if (depth > 0 && !trim(inner).empty()) parts.push_back(trim(inner));   // never closed
    if (const auto dash = outside.find(" - "); dash != std::string::npos && dash > 0) parts.push_back(trim(outside.substr(dash + 3)));
    return parts;
}

/// Words that make a release another mix of a song. "mix" alone counts too ("Extended Mix", "Club Mix"), except
/// "Original Mix", which is the song itself.
const char* const kRemixWords[] = {"remix", "rmx", "rework", "reworked", "bootleg", "flip", "vip", "mix"};

bool namesRemix(const std::string& normalized) {
    for (const char* w : kRemixWords)
        if (containsPhrase(normalized, w) && !(std::string_view(w) == "mix" && containsPhrase(normalized, "original mix")))
            return true;
    return false;
}

/// A remix the catalog title asks for: its decorations that name one ("Kygo Remix"), and the words in them that name
/// who made it ("kygo"); `asked` is false for the song itself (also "Original Mix", "Remastered", "Radio Edit").
struct RemixAsked {
    bool asked = false;
    std::vector<std::string> parts;   // as written
    std::vector<std::string> names;   // normalized
};

RemixAsked remixAsked(const std::string& title) {
    static const char* const generic[] = {"remix", "rmx", "rework", "reworked", "bootleg", "flip", "vip", "mix", "extended",
                                          "original", "radio", "club", "dub", "version", "edit", "feat", "ft", "featuring",
                                          "the", "a", "an", "and", "x", "vs", "with", "remastered", "remaster"};
    RemixAsked r;
    for (const auto& part : titleDecorations(title)) {
        if (!namesRemix(normalizeText(part)))
            continue;
        r.asked = true;
        r.parts.push_back(part);
        for (auto& t : tokens(part)) {
            const bool isGeneric = std::any_of(std::begin(generic), std::end(generic), [&](const char* g) { return t == g; });
            const bool digits = std::all_of(t.begin(), t.end(), [](char c) { return c >= '0' && c <= '9'; });
            if (!isGeneric && !digits && std::find(r.names.begin(), r.names.end(), t) == r.names.end())
                r.names.push_back(std::move(t));
        }
    }
    return r;
}

/// Share of the remixer's words in the video's title and channel (1 when the catalog names nobody).
double remixerShare(const RemixAsked& r, const std::string& titleAndChannel) {
    if (r.names.empty())
        return 1.0;
    std::size_t found = 0;
    for (const auto& n : r.names)
        if (containsPhrase(titleAndChannel, n))
            ++found;
    return static_cast<double>(found) / static_cast<double>(r.names.size());
}

// Words/phrases that indicate a different version than the catalog track, unless the catalog
// title itself contains them (e.g. a Spotify track that *is* a live recording or a remix).
const char* const kUnwantedPhrases[] = {
    "live", "live at", "concert", "cover", "remix", "karaoke", "instrumental", "sped up", "speed up",
    "slowed", "reverb", "8d", "8d audio", "nightcore", "acoustic", "reaction", "tutorial", "lesson",
    "1 hour", "10 hours", "1 saat", "loop", "bass boosted", "extended", "mashup", "piano version",
    "drum cover", "guitar cover", "parody", "teaser", "trailer", "behind the scenes", "fan made",
    "shorts", "edit audio", "mix", "megamix", "medley",
};

// Film songs come out in several languages under one title ("Saahore Baahubali" in Telugu, Tamil and Hindi), each
// release naming its language: "Baahubali 2 - The Conclusion (Hindi)". Their English names, as uploads write them.
const char* const kSongLanguages[] = {
    "hindi", "tamil", "telugu", "malayalam", "kannada", "bengali", "marathi", "punjabi", "gujarati", "bhojpuri", "odia",
};

} // namespace

std::string TrackMatcher::buildQuery(const TrackQuery& query) {
    auto title = coreTitle(query.title);
    // A remix names itself in the search, or YouTube answers with the original and the other remixes.
    for (const auto& part : remixAsked(query.title).parts)
        title += " " + part;
    if (query.artists.empty() || trim(query.artists.front()).empty())
        return title;
    return trim(query.artists.front()) + " - " + title;
}

std::string TrackMatcher::normalize(std::string_view text) { return normalizeText(text); }

bool TrackMatcher::fitsVersion(const TrackQuery& query, const std::string& videoTitle, const std::string& channel) {
    const RemixAsked remix = remixAsked(query.title);
    if (!remix.asked)
        return true;
    const auto title = normalizeText(videoTitle);
    return namesRemix(title) && remixerShare(remix, title + " " + normalizeText(channel)) > 0;
}

std::vector<TrackCandidate> TrackMatcher::rank(const TrackQuery& query,
                                               const std::vector<Search::VideoSearchResult>& results) const {
    const auto core = coreTitle(query.title);
    const auto coreTokens = tokens(core);
    const auto fullQueryText = normalizeText(query.title + " " + query.album);
    const auto primaryArtist = query.artists.empty() ? std::string() : query.artists.front();
    const auto primaryArtistTokens = tokens(primaryArtist);
    const auto primaryArtistCompact = compact(primaryArtist);
    const RemixAsked remix = remixAsked(query.title);
    std::vector<const char*> askedLanguages;   // the languages the catalog title / album names
    for (const char* language : kSongLanguages)
        if (containsPhrase(fullQueryText, language))
            askedLanguages.push_back(language);

    std::vector<TrackCandidate> candidates;
    std::unordered_set<std::string> seen;
    std::size_t index = 0;

    for (const auto& video : results) {
        if (!seen.insert(video.id().value()).second)
            continue;
        TrackCandidate c{video, 0, {}};
        const auto titleText = normalizeText(video.title());
        const auto channelText = normalizeText(video.author().channelTitle());
        const auto titleAndChannel = titleText + " " + channelText;
        auto note = [&](const std::string& reason, double delta) {
            c.score += delta;
            char buf[32];
            std::snprintf(buf, sizeof buf, " (%+.0f)", delta);
            c.reasons.push_back(reason + buf);
        };

        // Title similarity: share of the catalog title's words present in the video title.
        if (!coreTokens.empty()) {
            std::size_t matched = 0;
            for (const auto& t : coreTokens)
                if (containsPhrase(titleText, t))
                    ++matched;
            const double ratio = static_cast<double>(matched) / static_cast<double>(coreTokens.size());
            note("title " + std::to_string(static_cast<int>(ratio * 100)) + "%", 30.0 * ratio);
            // Same artist and length but another song is the most dangerous false positive.
            if (ratio < 0.5)
                note("title mismatch", -40);
        }

        // Primary artist in the title or channel name ("Daft Punk", "Daft Punk - Topic", "DaftPunkVEVO").
        bool artistMatched = false;
        if (!primaryArtistTokens.empty()) {
            std::size_t matched = 0;
            for (const auto& t : primaryArtistTokens)
                if (containsPhrase(titleAndChannel, t))
                    ++matched;
            double ratio = static_cast<double>(matched) / static_cast<double>(primaryArtistTokens.size());
            if (!primaryArtistCompact.empty() && compact(video.author().channelTitle()).find(primaryArtistCompact) != std::string::npos)
                ratio = 1.0;
            artistMatched = ratio >= 0.99;
            note("artist " + std::to_string(static_cast<int>(ratio * 100)) + "%", 25.0 * ratio);
        }
        // Featured artists: small bonus each.
        double featured = 0;
        for (std::size_t i = 1; i < query.artists.size() && featured < 6; ++i) {
            const auto artist = normalizeText(query.artists[i]);
            if (!artist.empty() && containsPhrase(titleAndChannel, artist))
                featured += 3;
        }
        if (featured > 0)
            note("featured artists", featured);

        // Duration: the strongest signal to reject music videos with intros, loops and compilations.
        if (!video.duration()) {
            note("no duration (live stream)", -40);
        } else if (query.duration) {
            const double diff = std::abs(std::chrono::duration<double>(*video.duration() - *query.duration).count());
            double score;
            if (diff <= 3) score = 1.0;
            else if (diff <= 10) score = 1.0 - (diff - 3) / 14.0;       // 1.0 .. 0.5
            else if (diff <= 30) score = 0.5 * (30 - diff) / 20.0;      // 0.5 .. 0
            else score = 0;
            note("duration diff " + std::to_string(static_cast<int>(diff)) + "s", 30.0 * score);
            if (diff > 30)
                note("duration far off", -25);
        } else {
            note("duration unknown", 15);
        }

        // Channel and title hints.
        const auto channelLower = toLower(video.author().channelTitle());
        if (artistMatched && endsWith(channelLower, " - topic"))
            note("official Topic channel", 12);
        else if (artistMatched && contains(channelLower, "vevo"))
            note("VEVO channel", 6);
        else if (artistMatched && !primaryArtistCompact.empty() && compact(video.author().channelTitle()) == primaryArtistCompact)
            note("artist's own channel", 8);
        if (containsPhrase(titleText, "official audio"))
            note("official audio", 8);
        else if (containsPhrase(titleText, "audio"))
            note("audio", 3);
        if (containsPhrase(titleText, "official video") || containsPhrase(titleText, "official music video"))
            note("official video", 3);
        if (containsPhrase(titleText, "lyrics") || containsPhrase(titleText, "lyric video"))
            note("lyrics", 2);

        // A remix the catalog asks for: the song itself or another remix is the wrong one; the remixer's name in the
        // title or channel is the right one.
        if (remix.asked) {
            if (!namesRemix(titleText)) {
                note("not the remix", -25);
            } else if (!remix.names.empty()) {
                const double share = remixerShare(remix, titleAndChannel);
                note("remixer " + std::to_string(static_cast<int>(share * 100)) + "%", share > 0 ? 15.0 * share : -20.0);
            }
        }

        // Unwanted variants not requested by the catalog title.
        int unwanted = 0;
        for (const char* phrase : kUnwantedPhrases) {
            if (containsPhrase(titleText, phrase) && !containsPhrase(fullQueryText, phrase)) {
                note(std::string("unwanted '") + phrase + "'", unwanted == 0 ? -25 : -10);
                ++unwanted;
            }
        }

        // Another language version: the catalog names the song's language, the video (or its channel) another one and
        // not this one. Naming the same one is the version asked for. Nothing named by the catalog: no signal.
        if (!askedLanguages.empty()) {
            const bool asked = std::any_of(askedLanguages.begin(), askedLanguages.end(),
                                           [&](const char* language) { return containsPhrase(titleAndChannel, language); });
            if (asked) {
                note("language asked for", 5);
            } else {
                for (const char* language : kSongLanguages)
                    if (containsPhrase(titleAndChannel, language)) {
                        note(std::string("other language '") + language + "'", -25);
                        break;
                    }
            }
        }

        // YouTube's own ranking is a weak signal too.
        const double rankBonus = std::max(0.0, 4.0 - 0.5 * static_cast<double>(index));
        if (rankBonus > 0)
            note("search rank #" + std::to_string(index + 1), rankBonus);

        ++index;
        candidates.push_back(std::move(c));
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const TrackCandidate& a, const TrackCandidate& b) { return a.score > b.score; });
    return candidates;
}

std::optional<TrackMatch> TrackMatcher::find(const TrackQuery& query, const CancellationToken& cancellationToken) const {
    auto results = youtube_.search().getVideos(buildQuery(query), options_.maxSearchResults, cancellationToken);
    auto ranked = rank(query, results);

    if (options_.enableFallbackSearch && (ranked.empty() || ranked.front().score < options_.minimumScore)) {
        std::string alternative = coreTitle(query.title);
        for (const auto& part : remixAsked(query.title).parts)
            alternative += " " + part;
        for (const auto& artist : query.artists)
            alternative += " " + artist;
        alternative += " audio";
        auto more = youtube_.search().getVideos(alternative, options_.maxSearchResults, cancellationToken);
        results.insert(results.end(), more.begin(), more.end());
        ranked = rank(query, results);
    }

    if (ranked.empty() || ranked.front().score < options_.minimumScore)
        return std::nullopt;

    TrackMatch match{std::move(ranked.front()), {}};
    match.alternatives.assign(std::make_move_iterator(ranked.begin() + 1), std::make_move_iterator(ranked.end()));
    return match;
}

std::optional<ResolvedTrack> TrackMatcher::resolve(const TrackQuery& query, const std::string& container,
                                                   const CancellationToken& cancellationToken) const {
    auto match = find(query, cancellationToken);
    if (!match)
        return std::nullopt;

    std::vector<TrackCandidate> candidates;
    candidates.push_back(std::move(match->best));
    for (auto& alternative : match->alternatives)
        candidates.push_back(std::move(alternative));

    std::size_t attempts = 0;
    for (std::size_t i = 0; i < candidates.size() && attempts < options_.maxResolveAttempts; ++i) {
        if (candidates[i].score < options_.minimumScore)
            break;
        ++attempts;
        try {
            auto manifest = youtube_.videos().streams().getManifest(candidates[i].video.id(), cancellationToken);
            std::shared_ptr<const Videos::Streams::IAudioStreamInfo> audio = manifest.tryGetBestAudioOnlyStream(container);
            if (!audio && !container.empty())
                audio = manifest.tryGetBestAudioOnlyStream();
            if (!audio)
                audio = Videos::Streams::tryGetWithHighestBitrate(manifest.getMuxedStreams());
            if (!audio)
                continue;
            ResolvedTrack resolved{std::move(candidates[i]), std::move(audio), {}};
            for (std::size_t j = 0; j < candidates.size(); ++j)
                if (j != i)
                    resolved.alternatives.push_back(std::move(candidates[j]));
            return resolved;
        } catch (const Exceptions::RequestLimitExceededException&) {
            throw;  // retrying other candidates would only make it worse
        } catch (const Exceptions::YoutubeExplodeException&) {
            // Region-locked, removed, age-restricted, cipher/player problems, a flaky request...:
            // try the next candidate.
        }
    }
    return std::nullopt;
}

} // namespace YoutubeExplode::Music
