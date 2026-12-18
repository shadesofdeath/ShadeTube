// macOS CoreText text shaping & font collection: Bricolage Grotesque + JetBrains Mono registered
// in-process with variable font axes (wght, opsz) and DirectWrite-matching uniform line metrics.
#include "gfx/Text.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Resources.h"
#include "core/Utf.h"

#import <AppKit/AppKit.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace st::gfx {

namespace {

std::wstring g_bundled = L"Bricolage Grotesque";
std::wstring g_display = L"Bricolage Grotesque";
std::wstring g_uiChoice;
std::wstring g_mono = L"JetBrains Mono";
uint64_t g_fontGeneration = 0;
std::vector<std::wstring> g_installed;
bool g_installedListed = false;
std::unordered_set<std::wstring> g_bundledFamilies;

constexpr FourCharCode kAxisWeight = 'wght';
constexpr FourCharCode kAxisOpsz = 'opsz';

NSString* toNSString(const std::wstring& s) {
    if (s.empty()) return @"";
    return [[NSString alloc] initWithBytes:s.data()
                                    length:s.size() * sizeof(wchar_t)
                                  encoding:NSUTF32LittleEndianStringEncoding];
}

std::wstring fromNSString(NSString* s) {
    if (!s || s.length == 0) return {};
    NSData* data = [s dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
    if (!data || data.length == 0) return {};
    return std::wstring(static_cast<const wchar_t*>(data.bytes), data.length / sizeof(wchar_t));
}

bool isNewline(wchar_t c) { return c == L'\n' || c == L'\r' || c == 0x2028 || c == 0x2029 || c == 0x85; }
bool isNewline16(char16_t c) { return c == u'\n' || c == u'\r' || c == 0x2028 || c == 0x2029 || c == 0x85; }
bool isSpace16(char16_t c) {
    return c == u' ' || c == u'\t' || c == 0xA0 || c == 0x3000 || (c >= 0x2000 && c <= 0x200B);
}

void appendUtf16(wchar_t wc, std::u16string& out) {
    uint32_t c = static_cast<uint32_t>(wc);
    if (c == 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
    if (c <= 0xFFFF) {
        out.push_back(static_cast<char16_t>(c));
    } else {
        c -= 0x10000;
        out.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
        out.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
    }
}

CGFloat cssWeightToNS(float weight) {
    if (weight <= 150.f) return NSFontWeightUltraLight;
    if (weight <= 250.f) return NSFontWeightThin;
    if (weight <= 350.f) return NSFontWeightLight;
    if (weight <= 450.f) return NSFontWeightRegular;
    if (weight <= 550.f) return NSFontWeightMedium;
    if (weight <= 650.f) return NSFontWeightSemibold;
    if (weight <= 750.f) return NSFontWeightBold;
    if (weight <= 850.f) return NSFontWeightHeavy;
    return NSFontWeightBlack;
}

CGFloat cssWeightToTrait(float weight) {
    // Map CSS 100..900 roughly to CoreText trait -1.0 .. 1.0
    if (weight <= 400.f) return -0.8 + (weight - 100.f) * (0.8 / 300.f);
    return (weight - 400.f) * (0.62 / 500.f);
}

struct FontKey {
    std::wstring family;
    int sizeMilli;
    int weightMilli;
    int opszMilli;
    uint64_t gen;
    bool operator==(const FontKey&) const = default;
};

struct FontKeyHash {
    size_t operator()(const FontKey& k) const {
        size_t h = std::hash<std::wstring>{}(k.family);
        h ^= std::hash<int>{}(k.sizeMilli) * 31;
        h ^= std::hash<int>{}(k.weightMilli) * 131;
        h ^= std::hash<int>{}(k.opszMilli) * 1031;
        h ^= std::hash<uint64_t>{}(k.gen) * 8191;
        return h;
    }
};

std::mutex g_fontMutex;
std::unordered_map<FontKey, CTFontRef, FontKeyHash> g_fontCache;

bool familyExists(const std::wstring& family) {
    if (family.empty()) return false;
    @autoreleasepool {
        NSString* nsFam = toNSString(family);
        if ([nsFam hasPrefix:@"."]) return true;
        NSDictionary* attrs = @{(__bridge NSString*)kCTFontFamilyNameAttribute : nsFam};
        CTFontDescriptorRef desc = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attrs);
        CFArrayRef matches = CTFontDescriptorCreateMatchingFontDescriptors(desc, nullptr);
        CFRelease(desc);
        const bool ok = matches && CFArrayGetCount(matches) > 0;
        if (matches) CFRelease(matches);
        return ok;
    }
}

bool hasLatinLetters(CTFontRef font) {
    if (!font) return false;
    const UniChar chars[3] = {'a', 'Z', 'e'};
    CGGlyph glyphs[3] = {0, 0, 0};
    return CTFontGetGlyphsForCharacters(font, chars, glyphs, 3);
}

CTFontRef getOrCreateCTFont(const std::wstring& family, float size, float weight, float opsz) {
    const float clampedSize = std::max(1.f, size);
    const FontKey key{
        family,
        static_cast<int>(std::lround(clampedSize * 1000.f)),
        static_cast<int>(std::lround(weight * 1000.f)),
        static_cast<int>(std::lround(opsz * 1000.f)),
        g_fontGeneration,
    };
    {
        std::lock_guard lock(g_fontMutex);
        if (auto it = g_fontCache.find(key); it != g_fontCache.end()) {
            return static_cast<CTFontRef>(CFRetain(it->second));
        }
    }

    CTFontRef result = nullptr;
    @autoreleasepool {
        NSString* nsFam = toNSString(family);
        if ([nsFam hasPrefix:@"."]) {
            NSFont* sysFont = [NSFont systemFontOfSize:clampedSize weight:cssWeightToNS(weight)];
            result = static_cast<CTFontRef>(CFRetain((__bridge CTFontRef)sysFont));
        } else {
            NSDictionary* baseAttrs = @{(__bridge NSString*)kCTFontFamilyNameAttribute : nsFam};
            CTFontDescriptorRef baseDesc = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)baseAttrs);
            CTFontRef probeFont = CTFontCreateWithFontDescriptor(baseDesc, clampedSize, nullptr);
            CFRelease(baseDesc);

            CFArrayRef axes = probeFont ? CTFontCopyVariationAxes(probeFont) : nullptr;
            NSMutableDictionary* variations = [NSMutableDictionary dictionary];
            bool hasWeightAxis = false;
            if (axes) {
                for (NSDictionary* axis in (__bridge NSArray*)axes) {
                    NSNumber* tagNum = axis[(__bridge NSString*)kCTFontVariationAxisIdentifierKey];
                    NSNumber* minNum = axis[(__bridge NSString*)kCTFontVariationAxisMinimumValueKey];
                    NSNumber* maxNum = axis[(__bridge NSString*)kCTFontVariationAxisMaximumValueKey];
                    if (!tagNum || !minNum || !maxNum) continue;
                    const uint32_t tag = [tagNum unsignedIntValue];
                    const double lo = [minNum doubleValue];
                    const double hi = [maxNum doubleValue];
                    if (tag == kAxisWeight) {
                        hasWeightAxis = true;
                        variations[tagNum] = @(std::clamp(static_cast<double>(weight), lo, hi));
                    } else if (tag == kAxisOpsz && opsz > 0.f) {
                        variations[tagNum] = @(std::clamp(static_cast<double>(opsz), lo, hi));
                    }
                }
                CFRelease(axes);
            }

            if (variations.count > 0 || !hasWeightAxis) {
                NSMutableDictionary* attrs = [NSMutableDictionary dictionary];
                attrs[(__bridge NSString*)kCTFontFamilyNameAttribute] = nsFam;
                if (variations.count > 0) {
                    attrs[(__bridge NSString*)kCTFontVariationAttribute] = variations;
                }
                if (!hasWeightAxis) {
                    attrs[(__bridge NSString*)kCTFontTraitsAttribute] = @{
                        (__bridge NSString*)kCTFontWeightTrait : @(cssWeightToTrait(weight)),
                    };
                }
                CTFontDescriptorRef styledDesc = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attrs);
                result = CTFontCreateWithFontDescriptor(styledDesc, clampedSize, nullptr);
                CFRelease(styledDesc);
            }
            if (!result) result = probeFont;
            else if (probeFont) CFRelease(probeFont);
        }
    }

    if (!result) {
        result = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, clampedSize, nullptr);
    }

    std::lock_guard lock(g_fontMutex);
    if (g_fontCache.size() > 512) {
        for (auto& [k, f] : g_fontCache) CFRelease(f);
        g_fontCache.clear();
    }
    auto [it, inserted] = g_fontCache.emplace(key, result);
    if (inserted) CFRetain(result);
    return result;
}

int stripSpaces16(const std::u16string& s, int from, int to, int* count = nullptr) {
    int n = 0;
    while (to > from && isSpace16(s[static_cast<size_t>(to - 1)])) {
        --to;
        ++n;
    }
    if (count) *count = n;
    return to;
}

void registerBundledFont(const wchar_t* resPath, const char* logName) {
    const auto data = res::load(resPath);
    if (data.empty()) {
        ST_LOG_WARN("fonts", "embedded font missing: {}", logName);
        return;
    }
    @autoreleasepool {
        CFDataRef cfData = CFDataCreateWithBytesNoCopy(
            kCFAllocatorDefault, reinterpret_cast<const UInt8*>(data.data()),
            static_cast<CFIndex>(data.size()), kCFAllocatorNull);
        if (!cfData) return;
        CFArrayRef descs = CTFontManagerCreateFontDescriptorsFromData(cfData);
        CFRelease(cfData);
        if (!descs || CFArrayGetCount(descs) == 0) {
            if (descs) CFRelease(descs);
            ST_LOG_WARN("fonts", "could not parse {}", logName);
            return;
        }
        CFIndex n = CFArrayGetCount(descs);
        for (CFIndex i = 0; i < n; ++i) {
            auto desc = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(descs, i));
            CFStringRef fam = static_cast<CFStringRef>(CTFontDescriptorCopyAttribute(desc, kCTFontFamilyNameAttribute));
            if (fam) {
                g_bundledFamilies.insert(fromNSString((__bridge NSString*)fam));
                CFRelease(fam);
            }
        }
        CFRelease(descs);

        NSURL* fontUrl = [[NSBundle mainBundle] URLForResource:[NSString stringWithUTF8String:logName]
                                                 withExtension:nil
                                                  subdirectory:@"assets/fonts"];
        if (!fontUrl) {
            std::error_code ec;
            const auto dir = paths::cacheDir() / "fonts";
            std::filesystem::create_directories(dir, ec);
            const auto file = dir / logName;
            if (!std::filesystem::exists(file, ec) || std::filesystem::file_size(file, ec) != data.size()) {
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                out.write(data.data(), static_cast<std::streamsize>(data.size()));
            }
            fontUrl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:file.c_str()]];
        }
        if (fontUrl) {
            CFErrorRef err = nullptr;
            if (!CTFontManagerRegisterFontsForURL((__bridge CFURLRef)fontUrl, kCTFontManagerScopeProcess, &err)) {
                if (err) {
                    if (CFErrorGetCode(err) != kCTFontManagerErrorAlreadyRegistered) {
                        ST_LOG_WARN("fonts", "register {} failed: {}", logName,
                                    [(__bridge NSError*)err localizedDescription].UTF8String ?: "");
                    }
                    CFRelease(err);
                }
            }
        }
    }
}

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

CGColorRef makeCGColor(const Color& c) {
    const CGFloat comps[4] = {
        std::clamp(c.r, 0.f, 1.f),
        std::clamp(c.g, 0.f, 1.f),
        std::clamp(c.b, 0.f, 1.f),
        std::clamp(c.a, 0.f, 1.f),
    };
    return CGColorCreate(srgbSpace(), comps);
}

CFDictionaryRef makeBaseTextAttrs(CTFontRef font, float tracking) {
    if (tracking != 0.f) {
        const CGFloat tr = static_cast<CGFloat>(tracking);
        CFNumberRef trackNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberCGFloatType, &tr);
        const void* keys[3] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, kCTTrackingAttributeName};
        const void* vals[3] = {font, kCFBooleanTrue, trackNum};
        CFDictionaryRef dict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
                                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(trackNum);
        return dict;
    }
    const void* keys[2] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
    const void* vals[2] = {font, kCFBooleanTrue};
    return CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

} // namespace

// ---- TextLayout ---------------------------------------------------------------------------------------------------

TextLayout::TextLayout(std::wstring_view text, const std::wstring& family, float size, float weight, float opsz,
                       float tracking, const Params& params)
    : family_(family),
      size_(size),
      weight_(weight),
      opsz_(opsz),
      tracking_(tracking),
      text_(text),
      p_(params) {
    baseFont_ = getOrCreateCTFont(family_, size_, weight_, opsz_);
    source_.reserve(text.size());
    sourceOffsets_.reserve(text.size() + 1);
    for (wchar_t wc : text) {
        sourceOffsets_.push_back(static_cast<int>(source_.size()));
        appendUtf16(wc, source_);
    }
    sourceOffsets_.push_back(static_cast<int>(source_.size()));
    display_ = source_;
    offsets_ = sourceOffsets_;
    p_.maxWidth = std::max(1.f, p_.maxWidth);
    rebuildTypesetter();
    applyWidth();
}

TextLayout::~TextLayout() {
    clearLines();
    if (typesetter_) {
        CFRelease(typesetter_);
        typesetter_ = nullptr;
    }
    if (baseFont_) {
        CFRelease(baseFont_);
        baseFont_ = nullptr;
    }
}

void TextLayout::clearLines() const {
    for (auto& l : lines_) {
        if (l.ctLine) CFRelease(l.ctLine);
    }
    lines_.clear();
    linesValid_ = false;
}

void TextLayout::SetMaxWidth(float w) {
    w = std::max(1.f, w);
    if (w == p_.maxWidth) return;
    p_.maxWidth = w;
    applyWidth();
}

void TextLayout::rebuildTypesetter() {
    if (typesetter_) {
        CFRelease(typesetter_);
        typesetter_ = nullptr;
    }
    CFStringRef str = CFStringCreateWithCharacters(kCFAllocatorDefault,
                                                   reinterpret_cast<const UniChar*>(display_.data()),
                                                   static_cast<CFIndex>(display_.size()));
    if (!str) return;
    CFDictionaryRef baseAttrs = makeBaseTextAttrs(baseFont_, tracking_);
    if (emphasis_.empty()) {
        CFAttributedStringRef astr = CFAttributedStringCreate(kCFAllocatorDefault, str, baseAttrs);
        if (astr) {
            typesetter_ = CTTypesetterCreateWithAttributedString(astr);
            CFRelease(astr);
        }
    } else {
        CFMutableAttributedStringRef mastr = CFAttributedStringCreateMutable(kCFAllocatorDefault, static_cast<CFIndex>(display_.size()));
        if (mastr) {
            CFAttributedStringReplaceString(mastr, CFRangeMake(0, 0), str);
            CFAttributedStringSetAttributes(mastr, CFRangeMake(0, CFStringGetLength(str)), baseAttrs, false);
            for (const Emphasis& e : emphasis_) {
                const int start = u16Index(e.pos);
                const int end = u16Index(e.pos + e.len);
                if (end <= start) continue;
                CTFontRef eFont = getOrCreateCTFont(family_, size_, e.weight, opsz_);
                CGColorRef cgCol = makeCGColor(e.color);
                CFDictionaryRef eAttrs = nullptr;
                if (tracking_ != 0.f) {
                    const CGFloat tr = static_cast<CGFloat>(tracking_);
                    CFNumberRef trackNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberCGFloatType, &tr);
                    const void* keys[4] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName,
                                           kCTForegroundColorAttributeName, kCTTrackingAttributeName};
                    const void* vals[4] = {eFont, kCFBooleanFalse, cgCol, trackNum};
                    eAttrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 4,
                                                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                    CFRelease(trackNum);
                } else {
                    const void* keys[3] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName,
                                           kCTForegroundColorAttributeName};
                    const void* vals[3] = {eFont, kCFBooleanFalse, cgCol};
                    eAttrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
                                                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                }
                if (eAttrs) {
                    CFAttributedStringSetAttributes(mastr, CFRangeMake(start, end - start), eAttrs, false);
                    CFRelease(eAttrs);
                }
                CGColorRelease(cgCol);
                CFRelease(eFont);
            }
            typesetter_ = CTTypesetterCreateWithAttributedString(mastr);
            CFRelease(mastr);
        }
    }
    if (baseAttrs) CFRelease(baseAttrs);
    CFRelease(str);
}

float TextLayout::advanceU16(const std::u16string& s) const {
    if (s.empty()) return 0.f;
    CFStringRef str = CFStringCreateWithCharactersNoCopy(
        kCFAllocatorDefault, reinterpret_cast<const UniChar*>(s.data()), static_cast<CFIndex>(s.size()), kCFAllocatorNull);
    if (!str) return 0.f;
    CFDictionaryRef attrs = makeBaseTextAttrs(baseFont_, tracking_);
    CFAttributedStringRef astr = CFAttributedStringCreate(kCFAllocatorDefault, str, attrs);
    CTLineRef line = astr ? CTLineCreateWithAttributedString(astr) : nullptr;
    const double w = line ? CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) : 0.0;
    if (line) CFRelease(line);
    if (astr) CFRelease(astr);
    if (attrs) CFRelease(attrs);
    CFRelease(str);
    return static_cast<float>(w);
}

void TextLayout::applyWidth() {
    clearLines();
    if (modified_) {
        display_ = source_;
        offsets_ = sourceOffsets_;
        modified_ = false;
        rebuildTypesetter();
    }
    trimmed_.clear();

    const int n16 = static_cast<int>(source_.size());
    struct CandLine {
        int start = 0;       // UTF-16 index in source_
        int end = 0;         // content end (before hard newline)
        int paraNext = 0;    // start of next line (after newline if hard break)
        bool hard = false;
        CTLineRef line = nullptr;
    };
    std::vector<CandLine> cands;

    auto breakParagraph = [&](int pStart, int pEnd, int pNext, bool hasHard) {
        if (!p_.wrap) {
            CTLineRef l = typesetter_ ? CTTypesetterCreateLine(typesetter_, CFRangeMake(pStart, pEnd - pStart)) : nullptr;
            cands.push_back({pStart, pEnd, pNext, hasHard, l});
            return;
        }
        int cur = pStart;
        if (cur == pEnd) {
            CTLineRef l = typesetter_ ? CTTypesetterCreateLine(typesetter_, CFRangeMake(cur, 0)) : nullptr;
            cands.push_back({cur, cur, pNext, hasHard, l});
            return;
        }
        while (cur < pEnd) {
            CFIndex count = typesetter_ ? CTTypesetterSuggestLineBreak(typesetter_, cur, p_.maxWidth) : (pEnd - cur);
            int next = std::min(pEnd, cur + static_cast<int>(std::max<CFIndex>(1, count)));
            // Keep CoreText break inside this paragraph
            CTLineRef l = typesetter_ ? CTTypesetterCreateLine(typesetter_, CFRangeMake(cur, next - cur)) : nullptr;
            const bool isLastInPara = (next == pEnd);
            cands.push_back({cur, next, isLastInPara ? pNext : next, isLastInPara && hasHard, l});
            cur = next;
        }
    };

    {
        int i = 0;
        int pStart = 0;
        while (i < n16) {
            if (isNewline16(source_[static_cast<size_t>(i)])) {
                int pEnd = i;
                int pNext = i + 1;
                if (source_[static_cast<size_t>(i)] == u'\r' && pNext < n16 && source_[static_cast<size_t>(pNext)] == u'\n') {
                    ++pNext;
                }
                breakParagraph(pStart, pEnd, pNext, true);
                pStart = pNext;
                i = pNext;
            } else {
                ++i;
            }
        }
        if (pStart < n16 || cands.empty()) {
            breakParagraph(pStart, n16, n16, false);
        } else if (n16 > 0 && isNewline16(source_.back())) {
            // Trailing newline starts an empty trailing paragraph line (matching DirectWrite / Pango)
            CTLineRef l = typesetter_ ? CTTypesetterCreateLine(typesetter_, CFRangeMake(n16, 0)) : nullptr;
            cands.push_back({n16, n16, n16, false, l});
        }
    }

    auto visibleWidthOf = [&](const CandLine& cl) -> float {
        if (!cl.line) return 0.f;
        const int trimmedEnd = stripSpaces16(source_, cl.start, cl.end);
        if (trimmedEnd <= cl.start) return 0.f;
        return static_cast<float>(CTLineGetOffsetForStringIndex(cl.line, trimmedEnd, nullptr));
    };

    const int count = static_cast<int>(cands.size());
    int limit = std::numeric_limits<int>::max();
    if (p_.trims) {
        if (p_.maxLines > 0) limit = p_.maxLines;
        else if (p_.maxHeight > 0 && p_.maxHeight < 99999.f)
            limit = std::max(1, static_cast<int>(std::floor((p_.maxHeight + 0.01f) / std::max(0.01f, p_.lineHeight))));
    }
    const int shown = p_.trims ? std::min(count, limit) : count;

    bool change = p_.trims && (count > shown);
    if (p_.trims && !change) {
        for (int i = 0; i < shown; ++i) {
            if (visibleWidthOf(cands[static_cast<size_t>(i)]) > p_.maxWidth + 0.5f) {
                change = true;
                break;
            }
        }
    }

    if (!change) {
        // Build lines directly from cands without re-shaping!
        const uint32_t len = length();
        const int align = p_.align;
        lines_.reserve(static_cast<size_t>(shown));
        for (int i = 0; i < shown; ++i) {
            CandLine& cl = cands[static_cast<size_t>(i)];
            Line l{};
            l.ctLine = cl.line;
            cl.line = nullptr;
            if (l.ctLine) {
                const double w = CTLineGetTypographicBounds(l.ctLine, nullptr, nullptr, nullptr);
                const double ws = CTLineGetTrailingWhitespaceWidth(l.ctLine);
                l.width = static_cast<float>(w);
                l.visible = std::max(0.f, static_cast<float>(w - ws));
            }
            l.start = position(cl.start);
            l.end = (i + 1 < shown) ? position(cands[static_cast<size_t>(i + 1)].start) : len;
            if (l.end < l.start) l.end = l.start;
            uint32_t e = l.end;
            while (e > l.start && isNewline(text_[e - 1])) --e;
            l.newline = l.end - e;
            uint32_t s = e;
            while (s > l.start && (text_[s - 1] == L' ' || text_[s - 1] == L'\t' || text_[s - 1] == 0xA0 || text_[s - 1] == 0x3000 ||
                                   (text_[s - 1] >= 0x2000 && text_[s - 1] <= 0x200B)))
                --s;
            l.trailingSpace = e - s;
            const float box = p_.maxWidth;
            l.x = align == 1 ? (box - l.visible) * 0.5f : align == 2 ? (box - l.visible) : 0.f;
            lines_.push_back(l);
        }
        for (auto& cl : cands) {
            if (cl.line) CFRelease(cl.line);
        }
        linesValid_ = true;
        return;
    }

    // Trimming active: build truncated display_ UTF-16 string and map offsets_ back to source text positions
    if (ellipsisW_ < 0.f) ellipsisW_ = advanceU16(u"\u2026");

    CFStringRef cfSource = CFStringCreateWithCharactersNoCopy(
        kCFAllocatorDefault, reinterpret_cast<const UniChar*>(source_.data()),
        static_cast<CFIndex>(source_.size()), kCFAllocatorNull);

    auto fit = [&](const CandLine& cl) -> int {
        if (!cl.line) return cl.start;
        const float targetW = std::max(0.f, p_.maxWidth - ellipsisW_);
        CFIndex hitIdx = CTLineGetStringIndexForPosition(cl.line, CGPointMake(targetW, 0));
        int candPos = std::clamp(static_cast<int>(hitIdx), cl.start, cl.end);
        while (candPos > cl.start) {
            // Snap to start of composed character sequence if needed
            if (cfSource && candPos < cl.end) {
                CFRange gr = CFStringGetRangeOfComposedCharactersAtIndex(cfSource, candPos);
                if (static_cast<int>(gr.location) < candPos && static_cast<int>(gr.location) >= cl.start) {
                    candPos = static_cast<int>(gr.location);
                }
            }
            const int end = stripSpaces16(source_, cl.start, candPos);
            const float adv = end > cl.start ? static_cast<float>(CTLineGetOffsetForStringIndex(cl.line, end, nullptr)) : 0.f;
            if (adv + ellipsisW_ <= p_.maxWidth + 0.5f) return end;
            if (candPos <= cl.start) break;
            if (cfSource) {
                CFRange gr = CFStringGetRangeOfComposedCharactersAtIndex(cfSource, candPos - 1);
                candPos = std::max(cl.start, static_cast<int>(gr.location));
            } else {
                --candPos;
            }
        }
        return cl.start;
    };

    std::u16string out;
    out.reserve(source_.size() + 8);
    std::vector<int> offsets(sourceOffsets_.size());
    size_t p = 0;
    const size_t len = sourceOffsets_.size() - 1;
    auto dropTo = [&](int u16) {
        while (p < len && sourceOffsets_[p] < u16) offsets[p++] = static_cast<int>(out.size());
    };
    auto copy = [&](int a, int b) {
        dropTo(a);
        const int shift = static_cast<int>(out.size()) - a;
        while (p < len && sourceOffsets_[p] < b) {
            offsets[p] = sourceOffsets_[p] + shift;
            ++p;
        }
        out.append(source_, static_cast<size_t>(a), static_cast<size_t>(b - a));
    };

    for (int i = 0; i < shown; ++i) {
        const CandLine& cl = cands[static_cast<size_t>(i)];
        const bool last = (i + 1 == shown);
        const bool cut = (last && count > shown && !cl.hard) || (visibleWidthOf(cl) > p_.maxWidth + 0.5f);
        if (cut) {
            copy(cl.start, fit(cl));
            dropTo(cl.end);
            out.push_back(u'\u2026');
        } else {
            copy(cl.start, cl.end);
        }
        trimmed_.push_back(cut);
        if (last) break;
        if (cl.hard) copy(cl.end, cl.paraNext);
        else out.push_back(u'\n');
    }
    dropTo(std::numeric_limits<int>::max());
    offsets[len] = static_cast<int>(out.size());

    if (cfSource) CFRelease(cfSource);
    for (auto& cl : cands) {
        if (cl.line) CFRelease(cl.line);
    }

    display_ = std::move(out);
    offsets_ = std::move(offsets);
    modified_ = true;
    rebuildTypesetter();
}

int TextLayout::u16Index(uint32_t pos) const {
    return offsets_[std::min<size_t>(pos, offsets_.size() - 1)];
}

uint32_t TextLayout::position(int u16Idx) const {
    const auto it = std::lower_bound(offsets_.begin(), offsets_.end(), u16Idx);
    return static_cast<uint32_t>(std::min<size_t>(static_cast<size_t>(it - offsets_.begin()), offsets_.size() - 1));
}

void TextLayout::emphasize(uint32_t pos, uint32_t len, float weight, const Color& color) {
    emphasis_.push_back({pos, len, weight, color});
    ellipsisW_ = -1.f;
    if (modified_) {
        display_ = source_;
        offsets_ = sourceOffsets_;
        modified_ = false;
    }
    rebuildTypesetter();
    applyWidth();
}

const std::vector<TextLayout::Line>& TextLayout::lines() const {
    if (linesValid_) return lines_;
    linesValid_ = true;
    lines_.clear();

    const int n16 = static_cast<int>(display_.size());
    int cur = 0;
    int lineIdx = 0;
    while (cur < n16 || lines_.empty()) {
        int end = cur;
        while (end < n16 && !isNewline16(display_[static_cast<size_t>(end)])) ++end;
        int next = end;
        if (next < n16) {
            if (display_[static_cast<size_t>(next)] == u'\r' && next + 1 < n16 &&
                display_[static_cast<size_t>(next + 1)] == u'\n') {
                next += 2;
            } else {
                next += 1;
            }
        }
        Line l{};
        l.ctLine = typesetter_ ? CTTypesetterCreateLine(typesetter_, CFRangeMake(cur, end - cur)) : nullptr;
        if (l.ctLine) {
            const double w = CTLineGetTypographicBounds(l.ctLine, nullptr, nullptr, nullptr);
            const double ws = CTLineGetTrailingWhitespaceWidth(l.ctLine);
            l.width = static_cast<float>(w);
            l.visible = std::max(0.f, static_cast<float>(w - ws));
        }
        l.start = position(cur);
        l.trimmed = static_cast<size_t>(lineIdx) < trimmed_.size() && trimmed_[static_cast<size_t>(lineIdx)];
        lines_.push_back(l);
        ++lineIdx;
        cur = next;
        if (next == n16 && n16 > 0 && isNewline16(display_.back())) {
            Line emptyLast{};
            emptyLast.ctLine = typesetter_ ? CTTypesetterCreateLine(typesetter_, CFRangeMake(n16, 0)) : nullptr;
            emptyLast.start = position(n16);
            emptyLast.trimmed = static_cast<size_t>(lineIdx) < trimmed_.size() && trimmed_[static_cast<size_t>(lineIdx)];
            lines_.push_back(emptyLast);
            break;
        }
        if (next >= n16) break;
    }

    const uint32_t len = length();
    const int align = p_.align;
    for (size_t i = 0; i < lines_.size(); ++i) {
        Line& l = lines_[i];
        l.end = i + 1 < lines_.size() ? lines_[i + 1].start : len;
        if (l.end < l.start) l.end = l.start;
        uint32_t e = l.end;
        while (e > l.start && isNewline(text_[e - 1])) --e;
        l.newline = l.end - e;
        uint32_t s = e;
        while (s > l.start && (text_[s - 1] == L' ' || text_[s - 1] == L'\t' || text_[s - 1] == 0xA0 || text_[s - 1] == 0x3000 ||
                               (text_[s - 1] >= 0x2000 && text_[s - 1] <= 0x200B)))
            --s;
        l.trailingSpace = e - s;
        const float box = p_.maxWidth;
        l.x = align == 1 ? (box - l.visible) * 0.5f : align == 2 ? (box - l.visible) : 0.f;
    }
    return lines_;
}

void TextLayout::draw(CGContextRef ctx, float x, float y, const Color& color, bool snapLines) const {
    if (!ctx || color.a <= 0.001f) return;
    const auto& ls = lines();
    if (ls.empty()) return;

    CGContextSaveGState(ctx);
    CGContextSetAllowsFontSmoothing(ctx, false);
    CGContextSetShouldSmoothFonts(ctx, false);
    CGContextSetRGBFillColor(ctx, std::clamp(color.r, 0.f, 1.f), std::clamp(color.g, 0.f, 1.f),
                             std::clamp(color.b, 0.f, 1.f), std::clamp(color.a, 0.f, 1.f));
    CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(1.0, -1.0));
    for (size_t i = 0; i < ls.size(); ++i) {
        const auto& l = ls[i];
        if (!l.ctLine) continue;
        float lx = x + l.x;
        float by = y + p_.lineHeight * static_cast<float>(i) + p_.baseline;
        if (snapLines) {
            lx = std::round(lx);
            by = std::round(by);
        }
        CGContextSetTextPosition(ctx, lx, by);
        CTLineDraw(l.ctLine, ctx);
    }
    CGContextRestoreGState(ctx);
}

void TextLayout::drawGradient(CGContextRef ctx, float x, float y, float gx0, float gx1, const Color& a,
                              const Color& b) const {
    if (!ctx) return;
    const auto& ls = lines();
    if (ls.empty()) return;

    float minX = 1e30f, maxX = -1e30f;
    for (const auto& l : ls) {
        if (!l.ctLine) continue;
        const float lw = std::max(l.visible, l.width);
        minX = std::min(minX, x + l.x);
        maxX = std::max(maxX, x + l.x + lw);
    }
    if (maxX <= minX) return;

    const float lo = std::min(gx0, gx1);
    const float hi = std::max(gx0, gx1);
    if (x + hi <= minX) {
        draw(ctx, x, y, gx0 <= gx1 ? b : a, false);
        return;
    }
    if (x + lo >= maxX) {
        draw(ctx, x, y, gx0 <= gx1 ? a : b, false);
        return;
    }

    const CGRect textBounds = CGRectMake(minX - 4.f, y - 4.f, (maxX - minX) + 8.f,
                                         p_.lineHeight * static_cast<float>(ls.size()) + 8.f);

    CGContextSaveGState(ctx);
    CGContextClipToRect(ctx, textBounds);
    CGContextBeginTransparencyLayerWithRect(ctx, textBounds, nullptr);
    draw(ctx, x, y, Color{1.f, 1.f, 1.f, 1.f}, false);
    CGContextSetBlendMode(ctx, kCGBlendModeSourceIn);

    CGColorSpaceRef cs = srgbSpace();
    const CGFloat comps[8] = {
        std::clamp(a.r, 0.f, 1.f), std::clamp(a.g, 0.f, 1.f), std::clamp(a.b, 0.f, 1.f), std::clamp(a.a, 0.f, 1.f),
        std::clamp(b.r, 0.f, 1.f), std::clamp(b.g, 0.f, 1.f), std::clamp(b.b, 0.f, 1.f), std::clamp(b.a, 0.f, 1.f),
    };
    const CGFloat locs[2] = {0.0, 1.0};
    CGGradientRef grad = CGGradientCreateWithColorComponents(cs, comps, locs, 2);
    CGContextDrawLinearGradient(ctx, grad, CGPointMake(x + gx0, y), CGPointMake(x + gx1, y),
                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGGradientRelease(grad);
    CGContextEndTransparencyLayer(ctx);
    CGContextRestoreGState(ctx);
}

// ---- measuring ----------------------------------------------------------------------------------------------------

namespace {

const TextLayout::Line* lineAt(TextLayout* layout, uint32_t pos, size_t* index) {
    const auto& ls = layout->lines();
    if (ls.empty()) return nullptr;
    size_t i = 0;
    while (i + 1 < ls.size() && pos >= ls[i + 1].start) ++i;
    if (index) *index = i;
    return &ls[i];
}

uint32_t nextCluster(TextLayout* layout, uint32_t pos) {
    const uint32_t len = layout->length();
    if (pos >= len) return len;
    return std::min(len, pos + 1);
}

} // namespace

TextMetrics textMetrics(TextLayout* layout) {
    TextMetrics m{};
    if (!layout) return m;
    const auto& ls = layout->lines();
    float left = 1e30f, width = 0, withSpace = 0;
    for (const auto& l : ls) {
        width = std::max(width, l.visible);
        withSpace = std::max(withSpace, l.width);
        left = std::min(left, l.x);
    }
    m.left = ls.empty() ? 0 : left;
    m.top = 0;
    m.width = width;
    m.widthIncludingTrailingWhitespace = withSpace;
    m.lineCount = static_cast<uint32_t>(std::max<size_t>(1, ls.size()));
    m.height = layout->lineHeight() * static_cast<float>(m.lineCount);
    m.layoutWidth = layout->GetMaxWidth();
    m.layoutHeight = layout->GetMaxHeight();
    return m;
}

std::vector<LineMetrics> lineMetrics(TextLayout* layout) {
    std::vector<LineMetrics> out;
    if (!layout) return out;
    const auto& ls = layout->lines();
    out.reserve(ls.size());
    for (const auto& l : ls) {
        LineMetrics m;
        m.length = l.end - l.start;
        m.newlineLength = l.newline;
        m.trailingWhitespaceLength = l.trailingSpace + l.newline;
        m.height = layout->lineHeight();
        m.baseline = layout->baseline();
        m.isTrimmed = l.trimmed;
        out.push_back(m);
    }
    return out;
}

HitTestMetrics hitTestPosition(TextLayout* layout, uint32_t pos, bool trailing, float* x, float* y) {
    HitTestMetrics m{};
    float px = 0, py = 0;
    size_t i = 0;
    if (const auto* l = layout ? lineAt(layout, std::min(pos, layout->length()), &i) : nullptr) {
        pos = std::min(pos, layout->length());
        const uint32_t next = nextCluster(layout, pos);
        const int u0 = layout->u16Index(pos);
        const int u1 = layout->u16Index(next);
        const float lead = l->ctLine ? static_cast<float>(CTLineGetOffsetForStringIndex(l->ctLine, u0, nullptr)) : 0.f;
        float trail = (l->ctLine && u1 > u0 && pos < l->end - l->newline)
                          ? static_cast<float>(CTLineGetOffsetForStringIndex(l->ctLine, u1, nullptr))
                          : lead;
        if (pos >= layout->length() || pos >= l->end - l->newline) trail = lead;
        const float top = layout->lineHeight() * static_cast<float>(i);
        px = l->x + (trailing ? trail : lead);
        py = top;
        m.textPosition = pos;
        m.length = next - pos;
        m.left = l->x + std::min(lead, trail);
        m.width = std::abs(trail - lead);
        m.top = top;
        m.height = layout->lineHeight();
        m.isText = pos < l->end - l->newline;
    }
    if (x) *x = px;
    if (y) *y = py;
    return m;
}

HitTestMetrics hitTestPoint(TextLayout* layout, float x, float y, bool* trailing, bool* inside) {
    HitTestMetrics m{};
    bool tr = false, in = false;
    if (layout && !layout->lines().empty()) {
        const auto& ls = layout->lines();
        const float lh = std::max(0.001f, layout->lineHeight());
        const int n = static_cast<int>(ls.size());
        const int i = std::clamp(static_cast<int>(std::floor(y / lh)), 0, n - 1);
        const auto& l = ls[static_cast<size_t>(i)];
        const float localX = x - l.x;
        int hitU16 = layout->u16Index(l.start);
        if (l.ctLine) {
            hitU16 = static_cast<int>(CTLineGetStringIndexForPosition(l.ctLine, CGPointMake(localX, 0)));
        }
        uint32_t pos = layout->position(hitU16);
        const uint32_t next = nextCluster(layout, pos);
        if (l.ctLine && next > pos && pos < l.end - l.newline) {
            const float x0 = static_cast<float>(CTLineGetOffsetForStringIndex(l.ctLine, layout->u16Index(pos), nullptr));
            const float x1 = static_cast<float>(CTLineGetOffsetForStringIndex(l.ctLine, layout->u16Index(next), nullptr));
            tr = (x1 > x0) && (localX > (x0 + x1) * 0.5f);
        }
        in = y >= 0 && y < lh * static_cast<float>(n) && localX >= 0 && localX <= l.width;
        m = hitTestPosition(layout, pos, false, nullptr, nullptr);
        m.top = lh * static_cast<float>(i);
        m.isText = m.isText && in;
    }
    if (trailing) *trailing = tr;
    if (inside) *inside = in;
    return m;
}

std::vector<HitTestMetrics> hitTestRange(TextLayout* layout, uint32_t pos, uint32_t len, float originX, float originY) {
    std::vector<HitTestMetrics> boxes;
    if (!layout) return boxes;
    const uint32_t end = std::min(layout->length(), pos + len);
    pos = std::min(pos, layout->length());
    const auto& ls = layout->lines();
    for (size_t i = 0; i < ls.size(); ++i) {
        const auto& l = ls[i];
        const uint32_t a = std::max(pos, l.start), b = std::min(end, l.end);
        if (a > b || (a == b && !(len == 0 && a == pos))) continue;
        if (a == b && i + 1 < ls.size() && a == ls[i + 1].start && a != l.start) continue;
        const float top = originY + layout->lineHeight() * static_cast<float>(i);
        const int uA = layout->u16Index(a);
        const int uB = layout->u16Index(b);
        const float x0 = l.ctLine ? static_cast<float>(CTLineGetOffsetForStringIndex(l.ctLine, uA, nullptr)) : 0.f;
        const float x1 = l.ctLine ? static_cast<float>(CTLineGetOffsetForStringIndex(l.ctLine, uB, nullptr)) : 0.f;
        HitTestMetrics m{};
        m.textPosition = a;
        m.length = b - a;
        m.left = originX + l.x + std::min(x0, x1);
        m.width = std::abs(x1 - x0);
        m.top = top;
        m.height = layout->lineHeight();
        m.isText = a < b;
        boxes.push_back(m);
    }
    return boxes;
}

void emphasizeRange(TextLayout* layout, uint32_t pos, uint32_t len, float weight, const Color& color) {
    if (layout && len > 0) layout->emphasize(pos, len, weight, color);
}

// ---- fonts --------------------------------------------------------------------------------------------------------

void Fonts::init() {
    registerBundledFont(L"fonts/BricolageGrotesque.ttf", "BricolageGrotesque.ttf");
    registerBundledFont(L"fonts/JetBrainsMono.ttf", "JetBrainsMono.ttf");

    if (!familyExists(g_bundled)) {
        ST_LOG_WARN("fonts", "Bricolage Grotesque unavailable, falling back to system UI font");
        g_bundled = segoeFamily();
    }
    g_display = g_bundled;

    if (!familyExists(g_mono)) {
        ST_LOG_WARN("fonts", "JetBrains Mono unavailable, falling back to Menlo");
        g_mono = L"Menlo";
    }
    ST_LOG_INFO("fonts", "display='{}' mono='{}'", toUtf8(g_display), toUtf8(g_mono));
}

const wchar_t* Fonts::displayFamily() { return g_display.c_str(); }
const wchar_t* Fonts::monoFamily() { return g_mono.c_str(); }

std::wstring Fonts::segoeFamily() {
    static std::wstring cached;
    if (!cached.empty()) return cached;
    @autoreleasepool {
        NSFont* sysFont = [NSFont systemFontOfSize:14.0];
        cached = sysFont.familyName ? fromNSString(sysFont.familyName) : L"Helvetica Neue";
    }
    return cached;
}

bool Fonts::usable(const std::wstring& family) {
    if (family.empty() || !familyExists(family)) return false;
    CTFontRef font = getOrCreateCTFont(family, 14.f, 400.f, 0.f);
    const bool ok = hasLatinLetters(font);
    if (font) CFRelease(font);
    return ok;
}

bool Fonts::setUiFamily(const std::wstring& family) {
    std::wstring next = g_bundled;
    bool ok = true;
    if (!family.empty() && family != g_bundled) {
        if (usable(family)) {
            next = family;
        } else {
            ST_LOG_WARN("fonts", "UI font \"{}\" is not installed or not usable: the bundled font stays", toUtf8(family));
            ok = false;
        }
    }
    g_uiChoice = ok ? family : std::wstring{};
    if (next == g_display) return ok;
    g_display = std::move(next);
    {
        std::lock_guard lock(g_fontMutex);
        for (auto& [k, f] : g_fontCache) CFRelease(f);
        g_fontCache.clear();
        ++g_fontGeneration;
    }
    ST_LOG_INFO("fonts", "UI font: {}", toUtf8(g_display));
    return ok;
}

const std::wstring& Fonts::uiFamily() { return g_uiChoice; }
uint64_t Fonts::generation() { return g_fontGeneration; }

const std::vector<std::wstring>& Fonts::installedFamilies() {
    if (g_installedListed) return g_installed;
    g_installedListed = true;
    @autoreleasepool {
        CFArrayRef names = CTFontManagerCopyAvailableFontFamilyNames();
        if (names) {
            const CFIndex n = CFArrayGetCount(names);
            for (CFIndex i = 0; i < n; ++i) {
                NSString* nsFam = (__bridge NSString*)CFArrayGetValueAtIndex(names, i);
                if (!nsFam || [nsFam hasPrefix:@"."]) continue;
                std::wstring fam = fromNSString(nsFam);
                if (g_bundledFamilies.contains(fam)) continue;
                CTFontRef font = getOrCreateCTFont(fam, 14.f, 400.f, 0.f);
                const bool latin = hasLatinLetters(font);
                if (font) CFRelease(font);
                if (latin) g_installed.push_back(std::move(fam));
            }
            CFRelease(names);
        }
    }
    std::sort(g_installed.begin(), g_installed.end(), [](const std::wstring& a, const std::wstring& b) {
        return toLowerTr(a) < toLowerTr(b);
    });
    g_installed.erase(std::unique(g_installed.begin(), g_installed.end()), g_installed.end());
    ST_LOG_INFO("fonts", "{} usable font families", g_installed.size());
    return g_installed;
}

ComPtr<TextLayout> makeFamilyLayout(std::wstring_view text, const std::wstring& family, float size, float weight,
                                    float maxWidth) {
    CTFontRef font = getOrCreateCTFont(family, size, weight, 0.f);
    const float ascent = font ? static_cast<float>(CTFontGetAscent(font)) : size * 0.8f;
    const float descent = font ? static_cast<float>(CTFontGetDescent(font)) : size * 0.2f;
    if (font) CFRelease(font);
    TextLayout::Params p;
    p.maxWidth = maxWidth;
    p.maxHeight = size * 1.4f;
    p.lineHeight = std::max(1.f, ascent + descent);
    p.baseline = ascent;
    p.trims = true;
    return adopt(new TextLayout(text, family, size, weight, 0.f, 0.f, p));
}

ComPtr<TextLayout> makeLayout(std::wstring_view text, const TextStyle& style, float maxWidth, const TextOptions& opts,
                              float maxHeight) {
    const float lineH = style.size * style.lineHeight;
    float h = maxHeight;
    if (h <= 0) h = opts.wrap ? 100000.f : lineH;
    if (opts.wrap && opts.maxLines > 0) h = std::min(h, lineH * static_cast<float>(opts.maxLines) + 0.5f);

    std::wstring upper;
    if (style.uppercase) {
        upper = toUpperTr(text);
        text = upper;
    }
    const float opsz = style.mono ? 0.f : (style.opsz > 0 ? style.opsz : std::clamp(style.size, 12.f, 96.f));
    TextLayout::Params p;
    p.maxWidth = maxWidth;
    p.maxHeight = h;
    p.lineHeight = lineH;
    p.baseline = lineH * 0.8f;
    p.align = static_cast<int>(opts.align);
    p.wrap = opts.wrap;
    p.trims = opts.ellipsis;
    if (opts.wrap && h < 99999.f) {
        p.maxLines = std::max(1, static_cast<int>(std::floor((h + 0.01f) / std::max(0.01f, lineH))));
    }
    return adopt(new TextLayout(text, style.mono ? g_mono : g_display, style.size, style.weight, opsz,
                                style.tracking * style.size, p));
}

} // namespace st::gfx
