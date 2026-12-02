#pragma once
// Text: private variable-font collection (Bricolage Grotesque + JetBrains Mono embedded in the exe), typography
// tokens, and a cached text-layout holder. Windows: DirectWrite (Text_dwrite.cpp); Linux: Pango + HarfBuzz with the
// bundled fonts registered in fontconfig (Text_pango.cpp), laid out to the same metrics (uniform line height, the
// baseline at 80 % of it, the same trimming).
//
// Typography tokens map 1:1 to tokens.dark.json -> typography.scale. Weight and optical size are set
// through variable-font axes (IDWriteFactory6::CreateTextFormat with DWRITE_FONT_AXIS_VALUEs; Pango font variations).
#include "gfx/Device.h"
#include "gfx/Types.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
typedef struct _PangoLayout PangoLayout;
#endif

namespace st::gfx {

// A laid-out text (its font, width, wrapping and trimming applied). Windows: IDWriteTextLayout4. Measured through the
// free functions below (metrics, lineMetrics, hitTest*), whose results have DirectWrite's fields and meaning. Text
// positions are indexes into the std::wstring the layout was made from (UTF-16 units on Windows, code points on Linux).
#ifdef _WIN32
using TextLayout = IDWriteTextLayout4;
using TextMetrics = DWRITE_TEXT_METRICS;
using LineMetrics = DWRITE_LINE_METRICS;
using HitTestMetrics = DWRITE_HIT_TEST_METRICS;
#else
struct TextMetrics {
    float left = 0, top = 0, width = 0, widthIncludingTrailingWhitespace = 0, height = 0, layoutWidth = 0, layoutHeight = 0;
    uint32_t maxBidiReorderingDepth = 1, lineCount = 0;
};
struct LineMetrics {
    uint32_t length = 0, trailingWhitespaceLength = 0, newlineLength = 0;
    float height = 0, baseline = 0;
    bool isTrimmed = false;
};
struct HitTestMetrics {
    uint32_t textPosition = 0, length = 0;
    float left = 0, top = 0, width = 0, height = 0;
    uint32_t bidiLevel = 0;
    bool isText = false, isTrimmed = false;
};
class TextLayout : public RefCounted {
public:
    // Made by makeLayout() / makeFamilyLayout(); takes over `layout`'s reference.
    TextLayout(PangoLayout* layout, std::wstring_view text, float maxWidth, float maxHeight, float lineHeight,
               float yOffset, bool trims);
    PangoLayout* pango() const { return layout_; }
    float GetMaxWidth() const { return maxWidth_; }
    float GetMaxHeight() const { return maxHeight_; }
    void SetMaxWidth(float w);
    // Pango byte index of a text position (code point index), and back.
    int byteIndex(uint32_t pos) const;
    uint32_t position(int byteIndex) const;
    uint32_t length() const { return static_cast<uint32_t>(offsets_.size() - 1); }
    // Where Pango's first line box starts below the layout box's top, so the baseline lands where DirectWrite puts it
    // (80 % down the uniform line height): add it to y when drawing.
    float yOffset() const { return yOffset_; }
    float lineHeight() const { return lineHeight_; }
    // The width the text would take untrimmed (DirectWrite reports that for a trimmed single line).
    float naturalWidth() const;

private:
    ~TextLayout() override;
    void applyWidth();
    PangoLayout* layout_;
    std::vector<int> offsets_;   // byte offset of each code point (+ the end)
    float maxWidth_, maxHeight_, lineHeight_, yOffset_;
    mutable float naturalW_ = -1;
    bool trims_;
};
#endif

TextMetrics textMetrics(TextLayout* layout);
std::vector<LineMetrics> lineMetrics(TextLayout* layout);
// The caret at text position `pos` (`trailing`: after that character): its point in *x, *y and the character's box.
HitTestMetrics hitTestPosition(TextLayout* layout, uint32_t pos, bool trailing, float* x, float* y);
// The character at layout point (x, y): *trailing = the point is on its second half; *inside = on the text at all.
HitTestMetrics hitTestPoint(TextLayout* layout, float x, float y, bool* trailing, bool* inside);
// The boxes covering [pos, pos + len) (one per visual run / row), offset by (originX, originY).
std::vector<HitTestMetrics> hitTestRange(TextLayout* layout, uint32_t pos, uint32_t len, float originX = 0,
                                         float originY = 0);
// Draws [pos, pos + len) at `weight` (variable weight axis; a static font's semibold face) in `color` instead of the
// color the layout is drawn with (search highlights).
void emphasizeRange(TextLayout* layout, uint32_t pos, uint32_t len, float weight, const Color& color);

struct TextStyle {
    float size = 14;
    float weight = 400;
    float lineHeight = 1.3f;   // multiplier of size
    float tracking = 0;        // em
    bool mono = false;
    bool uppercase = false;
    float opsz = 0;            // 0 = auto (clamp(size, 12, 96))

    TextStyle withWeight(float w) const { TextStyle s = *this; s.weight = w; return s; }
    TextStyle withSize(float px) const { TextStyle s = *this; s.size = px; return s; }
    bool operator==(const TextStyle&) const = default;
};

namespace type {
// Bricolage Grotesque
inline constexpr TextStyle hero{96, 800, 0.92f, -0.045f, false, false, 96};
inline constexpr TextStyle displayXL{88, 800, 0.90f, -0.05f, false, false, 96};
inline constexpr TextStyle displayL{64, 800, 1.0f, -0.04f, false, false, 96};
inline constexpr TextStyle displayM{56, 800, 1.0f, -0.04f, false, false, 96};
inline constexpr TextStyle displayS{36, 800, 1.0f, -0.04f};
inline constexpr TextStyle headline{28, 300, 1.1f, -0.02f};
inline constexpr TextStyle title{22, 700, 1.2f, -0.02f};
inline constexpr TextStyle sectionTitle{18, 700, 1.2f, -0.02f};
inline constexpr TextStyle bodyL{15, 400, 1.5f, 0};
inline constexpr TextStyle body{14, 600, 1.3f, 0};
inline constexpr TextStyle bodyRegular{14, 400, 1.3f, 0};
inline constexpr TextStyle secondary{13, 400, 1.3f, 0};
inline constexpr TextStyle caption{12, 400, 1.3f, 0};
inline constexpr TextStyle tiny{11, 400, 1.3f, 0};
inline constexpr TextStyle lyricActive{44, 800, 1.15f, -0.03f};
inline constexpr TextStyle lyricInactive{28, 500, 1.15f, -0.03f};
// JetBrains Mono
inline constexpr TextStyle monoLabel{10, 500, 1.3f, 0.14f, true, true};
inline constexpr TextStyle monoMeta{11, 400, 1.3f, 0.06f, true};
inline constexpr TextStyle monoDuration{12, 400, 1.0f, 0.04f, true};
inline constexpr TextStyle monoBadge{9, 700, 1.0f, 0.10f, true, true};
} // namespace type

enum class TextAlign { Leading, Center, Trailing };
enum class VAlign { Top, Center, Bottom };

struct TextOptions {
    TextAlign align = TextAlign::Leading;
    bool wrap = false;         // false = single line
    bool ellipsis = true;      // trim with "…" when it doesn't fit
    int maxLines = 0;          // with wrap: 0 = unlimited (clipped by maxHeight)
    bool operator==(const TextOptions&) const = default;
};

class Fonts {
public:
    static void init();       // builds the private collection from embedded fonts
#ifdef _WIN32
    static IDWriteFontCollection2* collection();
    static IDWriteTextFormat3* format(const TextStyle& style, const TextOptions& opts);   // cached
#endif
    static const wchar_t* displayFamily();
    static const wchar_t* monoFamily();

    // The UI font (every non-mono style; Ayarlar › Görünüm › Yazı tipi): "" = the bundled Bricolage Grotesque, else an
    // installed family ("Segoe UI Variable", "Inter"). A family that is not installed (or not usable for text) keeps
    // the bundled one and returns false. A change clears the format cache and bumps generation(), so every Text
    // re-shapes at its next use; the caller relayouts the windows and bumps Theme::generation() for baked output.
    static bool setUiFamily(const std::wstring& family);
    static const std::wstring& uiFamily();   // as set ("" = bundled)
    static bool usable(const std::wstring& family);   // installed, not a symbol font, has Latin letters
    static uint64_t generation();
    // Installed families usable for UI text, sorted (case-insensitive); enumerated once, then cached.
    static const std::vector<std::wstring>& installedFamilies();
    // "Segoe UI Variable" when installed (Windows 11), else "Segoe UI". Linux: the desktop's interface font (GNOME's
    // font-name setting, e.g. "Cantarell" / "Ubuntu Sans"), else "Sans".
    static std::wstring segoeFamily();
};

// One line of `text` in an arbitrary installed family (font previews; not cached, not tracked).
ComPtr<TextLayout> makeFamilyLayout(std::wstring_view text, const std::wstring& family, float size, float weight,
                                    float maxWidth);

// Creates a layout. maxHeight <= 0 means "one line tall" for single-line text or unbounded for wrap.
ComPtr<TextLayout> makeLayout(std::wstring_view text, const TextStyle& style, float maxWidth,
                              const TextOptions& opts = {}, float maxHeight = 0);

// Cached layout: rebuilds only when text/style/width/options change. Cheap to keep per widget.
class Text {
public:
    Text() = default;
    Text(std::wstring text, TextStyle style, TextOptions opts = {})
        : text_(std::move(text)), style_(style), opts_(opts) {}

    void setText(std::wstring text);
    void setText(std::string_view utf8);
    void setStyle(const TextStyle& style);
    void setOptions(const TextOptions& opts);
    const std::wstring& text() const { return text_; }
    const TextStyle& style() const { return style_; }
    bool empty() const { return text_.empty(); }

    // Layout for the given width (cached).
    TextLayout* layout(float maxWidth, float maxHeight = 0);
    // Measured size of the text (width = actual ink advance up to maxWidth).
    Size measure(float maxWidth = 100000.f, float maxHeight = 0);
    bool isTrimmed(float maxWidth);
    void reset() { layout_.Reset(); }

private:
    std::wstring text_;
    TextStyle style_{};
    TextOptions opts_{};
    ComPtr<TextLayout> layout_;
    float layoutW_ = -1, layoutH_ = -1;
    uint64_t fontGen_ = 0;   // Fonts::generation() the layout was shaped with
};

} // namespace st::gfx
