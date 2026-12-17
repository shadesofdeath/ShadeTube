#pragma once
// How the lyrics views draw and move their lines: Now Playing's lyrics tab, the full-screen karaoke view and the wide
// mini player share it (docs/DEVELOPMENT.md, "Lyrics rendering").
//
//  - Lines are drawn as geometry (gfx::TextShape): continuous antialiasing, fractional positions while they glide, a
//    scale transform while they grow or shrink, any brush (the karaoke fill's soft edge) - and cheaper per frame than
//    text. A shape is built on first use within a small per-frame budget; until then (and for lines with color emoji)
//    the line is drawn as text at the same place.
//  - LineMotion: every line's emphasis (1 = the sung line) and brightness follow the sung line through their own
//    animations, so a line change - or several in a row, or a seek - never snaps: each value turns from wherever it is.
//    Hareketi azalt / Windows' animation effects off: at once.
//  - The karaoke fill (fillRows): lyrics with word times fill word by word, smoothly through the word being sung
//    (pixel-linear between its start and end); Hareketi azalt: a whole word at once. Lines without word times keep
//    each view's own look.
//  - Duets: a line of the other voice goes to the other side (voiceAlign); background vocals are a smaller line under
//    the main one (SubLines with a fill).
#include "gfx/Canvas.h"
#include "gfx/Text.h"
#include "gfx/TextShape.h"
#include "lyrics/Lyrics.h"
#include "ui/Anim.h"

#include <cstdint>
#include <span>
#include <vector>

namespace st::app::lyricsview {

using gfx::Canvas;
using gfx::Color;
using gfx::Point;

// ---- Motion ----------------------------------------------------------------------------------------------------------

// A synced line's brightness (alpha of fg.primary) by its place relative to the sung line `active` (-1 = before the
// first): the sung line 1, the lines already sung `past`, the coming ones `future`, three or more lines away
// `distant` times that. Pure.
struct Dim {
    float past = 0.38f, future = 0.26f, distant = 0.65f;
};
float dimAlpha(int line, int active, const Dim& d);

// Hermite smoothstep of x between e0 and e1 (0..1). Pure.
float smoothstep(float e0, float e1, float x);

// Per-line emphasis and brightness easing towards the sung line.
class LineMotion {
public:
    static constexpr double kMs = 460;           // a line change (ui::motion::lyrics and a little)
    void reset(size_t lines);                     // new lyrics: everything at rest, no line sung
    // The sung line is now `active` (-1 = none yet). `instant`: no animation (first paint, a seek far away).
    void setActive(int active, const Dim& d, bool instant = false);
    int active() const { return active_; }
    float emphasis(size_t i) const;               // 0..1, eased
    float emphasisTarget(size_t i) const;         // where it is going (layout targets: the scroll position)
    float alpha(size_t i) const;
    bool moving() const;
    size_t size() const { return emph_.size(); }

private:
    std::vector<ui::Anim> emph_, alpha_;
    int active_ = -2;
};

// ---- Drawing ---------------------------------------------------------------------------------------------------------

// Where and how big: the layout's top-left at `origin` (DIPs), scaled by `scale` around `anchor` (layout coordinates;
// {0, 0} keeps the top-left in place, {width / 2, 0} the top's center).
struct Place {
    Point origin;
    float scale = 1.f;
    Point anchor{};
};

// Draws `text` laid out `width` wide in `color`: as its shape once built (`maxZoom`: the largest scale it is drawn at),
// as text until then.
void draw(Canvas& c, gfx::Text& text, gfx::TextShape& shape, float width, const Place& at, const Color& color,
          float maxZoom = 1.f);

// The karaoke fill: rows of `text` sung up to `fill[row]` (layout x; < -1e8 none of it, > 1e8 all of it) in `sung`,
// the rest in `rest`, with a soft edge `feather` DIPs wide centered on the fill's front.
void drawFill(Canvas& c, gfx::Text& text, gfx::TextShape& shape, float width, const Place& at, std::span<const float> fill,
              const Color& sung, const Color& rest, float feather);

// ---- The karaoke fill ------------------------------------------------------------------------------------------------

// A word as the fill sees it: `len` UTF-16 units from `start` of its line's text (its trailing spaces left out), sung
// from `t0` to `t1` (ms on the song's clock).
struct TimedRange {
    uint32_t start = 0, len = 0;
    int t0 = 0, t1 = 0;
};
// The words of a line: each sung to its end (Word::endMs), else until the next word starts, else until `lineEnd`
// (at most ~110 ms a character, 400 ms at least). Empty = the line has no word times. Pure.
std::vector<TimedRange> wordRanges(const std::vector<lyrics::Word>& words, int lineEnd);
// A line's own end: its endMs, else the next line's start (`next`, -1 = none), else 8 s on.
int lineEnd(const lyrics::Line& line, int next);

// Where the fill stands at `posMs` in `layout` (the line's text, `len` UTF-16 units), per visual row: the layout x it
// has reached (> 1e8 = the whole row, < -1e8 = none of it), for drawFill. Words: pixel-linear through the word being
// sung, its whole width once it ends, held through the pauses between words; `steps` (Hareketi azalt): a word fills at
// once when it starts. Returns false (and `fill` empty) when the layout can't be measured.
bool fillRows(gfx::TextLayout* layout, uint32_t len, std::span<const TimedRange> words, int posMs, bool steps,
              std::vector<float>& fill, bool rtl = false);
// The same for a sweep of the whole text: `frac` (0..1) of its width.
bool sweepRows(gfx::TextLayout* layout, uint32_t len, float frac, std::vector<float>& fill, bool rtl = false);
// True when the text's primary direction is right-to-left (Arabic, Hebrew, etc.).
bool isRtlText(std::wstring_view text);
// When the fill next changes at a step (Hareketi azalt): the next word start after `posMs`; -1 = none.
int nextWordStart(std::span<const TimedRange> words, int posMs);
// The line is being sung word by word at `posMs`: from its first word's start to its last word's end.
bool singing(std::span<const TimedRange> words, int posMs);

// A line on its singer's side in a duet (`duet`: Lyrics::duet()): Voice::One leading, Voice::Two trailing, both voices
// `both`. Lyrics without a second voice keep `normal`.
gfx::TextAlign voiceAlign(lyrics::Voice v, bool duet, gfx::TextAlign normal, gfx::TextAlign both);
// The scale anchor's x for a line aligned `a` in `width` (a line grows from its own side).
float anchorX(gfx::TextAlign a, float width);

// Smaller lines under the lyric lines (the translation, the romanization, background vocals): one text per lyric line
// ("" = none under it), measured once per width, drawn through their shapes. A line scrolled away releases its layout
// and shape.
class SubLines {
public:
    void set(const std::vector<std::wstring>& lines, const gfx::TextStyle& style, gfx::TextAlign align);
    // Each line aligned on its own (a duet's lines on their singers' sides); `align` shorter than `lines`: Leading.
    void set(const std::vector<std::wstring>& lines, const gfx::TextStyle& style, const std::vector<gfx::TextAlign>& align);
    void clear();
    void setStyle(const gfx::TextStyle& style);
    bool any() const { return !text_.empty(); }
    bool has(size_t i) const { return i < text_.size() && !text_[i].empty(); }
    float height(size_t i, float width);   // the text's height at `width`; 0 = nothing under line i
    void draw(Canvas& c, size_t i, float width, const Place& at, const Color& color);
    // With the karaoke fill (background vocals): `fill` from fillRows on layout(i, width).
    void drawFill(Canvas& c, size_t i, float width, const Place& at, std::span<const float> fill, const Color& sung,
                  const Color& rest, float feather);
    gfx::TextLayout* layout(size_t i, float width);     // nullptr = nothing under line i
    uint32_t length(size_t i) const;                     // UTF-16 units
    void release(size_t i);

private:
    std::vector<gfx::Text> text_;
    std::vector<gfx::TextShape> shape_;
    std::vector<float> h_;
    float hw_ = -1;
};

// Draws 3 pulsing interlude dots (• • •) for >= 5 s instrumental gaps or empty cue lines.
void drawInterludeDots(Canvas& c, const gfx::Rect& slot, gfx::TextAlign align, double clockMs, float progress,
                       const Color& activeColor, const Color& restColor, bool reducedMotion);

// Target Gaussian blur sigma (DIPs) by distance from active line, attenuated during transitions
// and cleared toward 0 when hovered or manually scrolled (`clearAmount` in 0..1).
float progressiveBlurSigma(int line, int active, float emphasis, float clearAmount, bool reducedMotion);

// Per-line blurred-text bitmap cache (GPU CoreImage CIGaussianBlur on macOS 26), released as lines scroll off screen.
class BlurredLines {
public:
    void reset(size_t count);
    void release(size_t i);
    void clear();
    // Draws the cached blurred layer for line `i` and returns the remaining sharp text alpha multiplier in [0, 1].
    float draw(Canvas& c, size_t i, gfx::Text& text, float width, const Point& origin, float sigmaDip,
               const Color& inkColor, float alpha, float drawScale = 1.f, float anchorX = 0.f);

private:
    struct Entry {
        gfx::BitmapPtr bmp;
        float pad = 0, dipW = 0, dipH = 0;
        float sigma = 0, width = 0, scale = 0;
        uint64_t themeGen = 0;
    };
    std::vector<Entry> entries_;
};

// Pixel grid: `v` rounded / ceiled to whole device pixels of `c` (resting lines land on the grid: crisp baselines).
float snap(const Canvas& c, float v);
float ceilPx(const Canvas& c, float v);

// Shapes built this frame / in total (SHADETUBE_NP_LOG).
int buildsThisFrame();

} // namespace st::app::lyricsview
