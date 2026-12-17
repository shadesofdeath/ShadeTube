#include "app/LyricsRender.h"

#ifdef ST_NATIVE_MAC
#include "app/LyricsBlur_mac.h"
#endif
#include "core/Utf.h"
#include "gfx/Device.h"
#include "gfx/Theme.h"

#include <algorithm>
#include <cmath>
#ifndef _WIN32
#include <cstdlib>
#endif

namespace st::app::lyricsview {

using gfx::ComPtr;

namespace {

// Shapes built per frame at most (each ~0.3-0.7 ms): opening a view or a new song builds the lines on screen over a few
// frames, drawn as text meanwhile.
constexpr int kBuildsPerFrame = 3;
double g_budgetFrame = -1;
int g_builds = 0;

#ifdef _WIN32   // Linux lays the lines out as text each frame: no shapes to budget
bool takeBuild() {
    if (ui::frame::now() != g_budgetFrame) {
        g_budgetFrame = ui::frame::now();
        g_builds = 0;
    }
    if (g_builds >= kBuildsPerFrame) return false;
    ++g_builds;
    return true;
}
#endif

#ifdef _WIN32
// The karaoke fill's gradient (sung -> rest), kept while its colors stay; a device object, so the idle release drops it.
struct FillBrush {
    ComPtr<ID2D1LinearGradientBrush> brush;
    Color sung{}, rest{};
    uint64_t generation = 0;
};
FillBrush g_fill;

ID2D1LinearGradientBrush* fillBrush(ID2D1DeviceContext5* dc, const Color& sung, const Color& rest) {
    static const int hook = gfx::Device::get().addReleaseHook([] { g_fill.brush.Reset(); });
    (void)hook;
    const uint64_t gen = gfx::Device::get().generation();
    auto same = [](const Color& a, const Color& b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; };
    if (!g_fill.brush || g_fill.generation != gen || !same(g_fill.sung, sung) || !same(g_fill.rest, rest)) {
        g_fill.brush.Reset();
        const D2D1_GRADIENT_STOP stops[] = {{0.f, sung.d2d()}, {1.f, rest.d2d()}};
        ComPtr<ID2D1GradientStopCollection> coll;
        if (FAILED(dc->CreateGradientStopCollection(stops, 2, &coll))) return nullptr;
        if (FAILED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {1, 0}), coll.Get(), &g_fill.brush)))
            return nullptr;
        g_fill.sung = sung;
        g_fill.rest = rest;
        g_fill.generation = gen;
    }
    return g_fill.brush.Get();
}
#endif

gfx::Matrix localTransform(const Place& at) {
    return gfx::Matrix::Scale(at.scale, at.scale, {at.anchor.x, at.anchor.y}) *
           gfx::Matrix::Translation(at.origin.x, at.origin.y);
}

// The shape of `text` at `width`, built now if this frame's budget allows; nullptr = draw the layout instead.
const gfx::TextShape* readyShape(Canvas& c, gfx::Text& text, gfx::TextShape& shape, float width, float maxZoom,
                                 gfx::TextLayout*& layout) {
    layout = text.layout(width);
    if (!layout) return nullptr;
#ifdef _WIN32
    // Dev: SHADETUBE_LYRICS_SHAPES=0 draws the lines as text (A/B of quality and cost).
    static const bool shapes = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"SHADETUBE_LYRICS_SHAPES", v, 8) == 0 || v[0] != L'0';
    }();
    if (!shapes) return nullptr;
    const float px = c.scale();
    if (!shape.builtFor(layout, px)) {
        if (!takeBuild()) {
            ui::frame::requestNext();   // built in one of the next frames
            return nullptr;
        }
        shape.build(c.dc(), layout, px, maxZoom);
    }
    return shape.usable() ? &shape : nullptr;
#else
    // No shapes on Linux (gfx/TextShape.h): cairo draws the outlines with continuous antialiasing anyway.
    (void)c, (void)shape, (void)maxZoom;
    return nullptr;
#endif
}

// The text fallback: unscaled as Canvas::text draws (on whole pixels), scaled under the same transform as the shape.
#ifdef _WIN32
void drawLayout(Canvas& c, IDWriteTextLayout* layout, const Place& at, ID2D1Brush* brush) {
    auto* dc = c.dc();
    if (std::abs(at.scale - 1.f) < 1e-4f) {
        const float s = c.scale();
        dc->DrawTextLayout({std::round(at.origin.x * s) / s, std::round(at.origin.y * s) / s}, layout, brush,
                           D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        return;
    }
    D2D1_MATRIX_3X2_F cur;
    dc->GetTransform(&cur);
    dc->SetTransform(localTransform(at) * *gfx::Matrix::ReinterpretBaseType(&cur));
    dc->DrawTextLayout({0, 0}, layout, brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
    dc->SetTransform(cur);
}
#else
// What a run of lyric text is painted with: a color, or the karaoke fill (sung -> rest from x0 to x1, layout x).
struct Ink {
    Color color{};
    bool gradient = false;
    float x0 = 0, x1 = 0;
    Color sung{}, rest{};
};

void drawLayout(Canvas& c, gfx::TextLayout* layout, const Place& at, const Ink& ink) {
    auto paint = [&](gfx::Point o) {
        if (ink.gradient) c.textGradient(layout, o, ink.x0, ink.x1, ink.sung, ink.rest);
        else c.textUnsnapped(layout, o, ink.color);
    };
    if (std::abs(at.scale - 1.f) < 1e-4f) {
        const float s = c.scale();
        paint({std::round(at.origin.x * s) / s, std::round(at.origin.y * s) / s});
        return;
    }
    c.pushTransform(localTransform(at));
    paint({0, 0});
    c.popTransform();
}
#endif

} // namespace

float dimAlpha(int line, int active, const Dim& d) {
    if (line == active) return 1.f;
    const float a = line < active ? d.past : d.future;
    return std::abs(line - active) >= 3 ? a * d.distant : a;
}

float smoothstep(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

// ---- LineMotion --------------------------------------------------------------------------------------------------------

void LineMotion::reset(size_t lines) {
    emph_.assign(lines, ui::Anim(0.f));
    alpha_.assign(lines, ui::Anim(0.f));
    active_ = -2;
}

void LineMotion::setActive(int active, const Dim& d, bool instant) {
    if (active == active_ && !instant) return;
    const bool first = active_ == -2;
    active_ = active;
    for (size_t i = 0; i < emph_.size(); ++i) {
        const int line = static_cast<int>(i);
        const float e = line == active ? 1.f : 0.f;
        const float a = dimAlpha(line, active, d);
        if (instant || first) {
            emph_[i].snap(e);
            alpha_[i].snap(a);
        } else {
            emph_[i].to(e, kMs, ui::Ease::Standard);
            alpha_[i].to(a, kMs, ui::Ease::Standard);
        }
    }
}

float LineMotion::emphasis(size_t i) const { return i < emph_.size() ? std::clamp(emph_[i].value(), 0.f, 1.f) : 0.f; }
float LineMotion::emphasisTarget(size_t i) const { return i < emph_.size() ? emph_[i].target() : 0.f; }
float LineMotion::alpha(size_t i) const { return i < alpha_.size() ? alpha_[i].value() : 0.f; }

bool LineMotion::moving() const {
    return std::any_of(emph_.begin(), emph_.end(), [](const ui::Anim& a) { return a.running(); }) ||
           std::any_of(alpha_.begin(), alpha_.end(), [](const ui::Anim& a) { return a.running(); });
}

// ---- Drawing -----------------------------------------------------------------------------------------------------------

void draw(Canvas& c, gfx::Text& text, gfx::TextShape& shape, float width, const Place& at, const Color& color, float maxZoom) {
    if (text.empty() || color.a <= 0.001f || width <= 0) return;
    gfx::TextLayout* layout = nullptr;
#ifdef _WIN32
    if (const auto* s = readyShape(c, text, shape, width, maxZoom, layout)) {
        s->draw(c, at.origin, c.solid(color), at.scale, at.anchor);
        return;
    }
    if (layout) drawLayout(c, layout, at, c.solid(color));
#else
    readyShape(c, text, shape, width, maxZoom, layout);
    if (layout) drawLayout(c, layout, at, Ink{color});
#endif
}

void drawFill(Canvas& c, gfx::Text& text, gfx::TextShape& shape, float width, const Place& at, std::span<const float> fill,
              const Color& sung, const Color& rest, float feather) {
    if (text.empty() || width <= 0) return;
    gfx::TextLayout* layout = nullptr;
    const auto* s = readyShape(c, text, shape, width, 1.f, layout);
    if (!layout) return;
    feather = std::max(1.f, feather);
#ifdef _WIN32
    auto brushFor = [&](size_t row) -> ID2D1Brush* {
        const float f = row < fill.size() ? fill[row] : -1e9f;
        if (f > 1e8f) return c.solid(sung);
        if (f < -1e8f) return c.solid(rest);
        auto* g = fillBrush(c.dc(), sung, rest);
        if (!g) return c.solid(f > 0 ? sung : rest);
        g->SetStartPoint({f - feather * 0.5f, 0});
        g->SetEndPoint({f + feather * 0.5f, 0});
        return g;
    };
    if (s) {
        for (size_t r = 0; r < s->rowCount(); ++r) s->drawRow(c, r, at.origin, brushFor(r), at.scale, at.anchor);
        return;
    }
#else
    (void)s;
    const bool rtl = isRtlText(text.text());
    auto brushFor = [&](size_t row) {
        const float f = row < fill.size() ? fill[row] : -1e9f;
        Ink ink{f > 0 ? sung : rest};
        if (f <= 1e8f && f >= -1e8f) {
            ink = rtl ? Ink{sung, true, f + feather * 0.5f, f - feather * 0.5f, sung, rest}
                      : Ink{sung, true, f - feather * 0.5f, f + feather * 0.5f, sung, rest};
        } else {
            ink.color = f > 1e8f ? sung : rest;
        }
        return ink;
    };
#endif
    // Text fallback (color emoji in the line; every line on Linux): each row on its own, clipped to its band
    // (horizontal edges only).
    const auto lines = gfx::lineMetrics(layout);
    const size_t count = lines.size();
    if (count == 0) return;
    float top = 0;
    const float wide = 1e5f;
    for (size_t r = 0; r < count; ++r) {
        const float y0 = at.origin.y + at.anchor.y + (top - at.anchor.y) * at.scale;
        const float y1 = at.origin.y + at.anchor.y + (top + lines[r].height - at.anchor.y) * at.scale;
        c.pushClip({-wide, r == 0 ? y0 - wide : y0, wide * 2, (r == 0 ? wide : 0) + (r + 1 == count ? wide : 0) + y1 - y0});
        drawLayout(c, layout, at, brushFor(r));
        c.popClip();
        top += lines[r].height;
    }
}

// ---- The karaoke fill ------------------------------------------------------------------------------------------------

namespace {

std::vector<gfx::HitTestMetrics> rangeBoxes(gfx::TextLayout* layout, uint32_t pos, uint32_t len) {
    if (!layout || len == 0) return {};
    return gfx::hitTestRange(layout, pos, len);
}

float widthOf(const std::vector<gfx::HitTestMetrics>& boxes) {
    float w = 0;
    for (const auto& b : boxes) w += b.width;
    return w;
}

// `sweep` DIPs of the text's boxes (one per visual row, in reading order) -> each row's fill x.
bool rowsFromSweep(gfx::TextLayout* layout, const std::vector<gfx::HitTestMetrics>& boxes, float sweep,
                   std::vector<float>& fill, bool rtl) {
    fill.clear();
    const auto metrics = gfx::lineMetrics(layout);
    const size_t rows = metrics.size();
    if (rows == 0) return false;
    fill.assign(rows, -1e9f);
    float acc = 0;
    for (const auto& b : boxes) {
        float top = 0;
        size_t row = 0;
        for (; row + 1 < rows && top + metrics[row].height * 0.5f < b.top; ++row) top += metrics[row].height;
        const float cover = std::clamp(sweep - acc, 0.f, b.width);
        if (cover >= b.width - 0.01f) {
            fill[row] = 1e9f;
        } else if (cover > 0) {
            const float edge = rtl ? (b.left + b.width - cover) : (b.left + cover);
            if (fill[row] < -1e8f) fill[row] = edge;
            else if (fill[row] < 1e8f) fill[row] = rtl ? std::min(fill[row], edge) : std::max(fill[row], edge);
        }
        acc += b.width;
    }
    return true;
}

} // namespace

std::vector<TimedRange> wordRanges(const std::vector<lyrics::Word>& words, int lineEnd) {
    std::vector<TimedRange> out;
    out.reserve(words.size());
    uint32_t at = 0;
    for (size_t k = 0; k < words.size(); ++k) {
        const std::wstring w = toWide(words[k].text);
        uint32_t len = static_cast<uint32_t>(w.size());
        while (len > 0 && (w[len - 1] == L' ' || w[len - 1] == L'\t')) --len;   // the space after it is not sung
        TimedRange r{at, len, words[k].timeMs, words[k].endMs};
        if (r.t1 <= r.t0) {
            const int next = k + 1 < words.size() ? words[k + 1].timeMs : -1;
            r.t1 = next > r.t0 ? next : std::min(std::max(lineEnd, r.t0 + 1), r.t0 + std::max(400, static_cast<int>(len) * 110));
        }
        out.push_back(r);
        at += static_cast<uint32_t>(w.size());
    }
    return out;
}

int lineEnd(const lyrics::Line& line, int next) {
    if (line.endMs > line.timeMs) return line.endMs;
    if (next > line.timeMs) return next;
    return line.timeMs + 8000;
}

bool fillRows(gfx::TextLayout* layout, uint32_t len, std::span<const TimedRange> words, int posMs, bool steps,
              std::vector<float>& fill, bool rtl) {
    fill.clear();
    if (!layout || len == 0) return false;
    const auto boxes = rangeBoxes(layout, 0, len);
    if (boxes.empty()) return false;
    const TimedRange* curW = nullptr;
    for (const auto& w : words) {
        if (posMs < w.t0 || w.start >= len) break;
        curW = &w;
    }
    float sweep = 0;
    if (curW) {
        const uint32_t wl = std::min(curW->len, len - curW->start);
        const float before = widthOf(rangeBoxes(layout, 0, curW->start));
        const float own = widthOf(rangeBoxes(layout, curW->start, wl));
        float frac = 1.f;
        if (!steps && curW->t1 > curW->t0) {
            frac = std::clamp(static_cast<float>(posMs - curW->t0) / static_cast<float>(curW->t1 - curW->t0), 0.f, 1.f);
        }
        sweep = before + frac * own;
    }
    return rowsFromSweep(layout, boxes, sweep, fill, rtl);
}

bool sweepRows(gfx::TextLayout* layout, uint32_t len, float frac, std::vector<float>& fill, bool rtl) {
    fill.clear();
    if (!layout || len == 0) return false;
    const auto boxes = rangeBoxes(layout, 0, len);
    if (boxes.empty()) return false;
    return rowsFromSweep(layout, boxes, widthOf(boxes) * std::clamp(frac, 0.f, 1.f), fill, rtl);
}

bool isRtlText(std::wstring_view text) {
    for (wchar_t ch : text) {
        const uint32_t c = static_cast<uint32_t>(ch);
        if ((c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF))
            return true;
        if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= 0x00C0 && c <= 0x024F))
            return false;
    }
    return false;
}

int nextWordStart(std::span<const TimedRange> words, int posMs) {
    for (const auto& w : words)
        if (w.t0 > posMs) return w.t0;
    return -1;
}

bool singing(std::span<const TimedRange> words, int posMs) {
    return !words.empty() && posMs >= words.front().t0 - 50 && posMs <= words.back().t1 + 50;
}

gfx::TextAlign voiceAlign(lyrics::Voice v, bool duet, gfx::TextAlign normal, gfx::TextAlign both) {
    if (!duet) return normal;
    switch (v) {
    case lyrics::Voice::One: return gfx::TextAlign::Leading;
    case lyrics::Voice::Two: return gfx::TextAlign::Trailing;
    case lyrics::Voice::Both: return both;
    }
    return normal;
}

float anchorX(gfx::TextAlign a, float width) {
    switch (a) {
    case gfx::TextAlign::Center: return width * 0.5f;
    case gfx::TextAlign::Trailing: return width;
    default: return 0;
    }
}

// ---- SubLines ----------------------------------------------------------------------------------------------------------

void SubLines::set(const std::vector<std::wstring>& lines, const gfx::TextStyle& style, gfx::TextAlign align) {
    set(lines, style, std::vector<gfx::TextAlign>(lines.size(), align));
}

void SubLines::set(const std::vector<std::wstring>& lines, const gfx::TextStyle& style, const std::vector<gfx::TextAlign>& align) {
    clear();
    gfx::TextOptions wrap;
    wrap.wrap = true;
    text_.reserve(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        wrap.align = i < align.size() ? align[i] : gfx::TextAlign::Leading;
        text_.emplace_back(lines[i], style, wrap);
    }
    shape_.resize(lines.size());
    h_.assign(lines.size(), -1.f);
}

void SubLines::clear() {
    text_ = {};
    shape_ = {};
    h_ = {};
    hw_ = -1;
}

void SubLines::setStyle(const gfx::TextStyle& style) {
    for (auto& t : text_) t.setStyle(style);
    h_.assign(text_.size(), -1.f);
}

float SubLines::height(size_t i, float width) {
    if (!has(i)) return 0;
    if (width != hw_ || h_.size() != text_.size()) {
        h_.assign(text_.size(), -1.f);
        hw_ = width;
    }
    if (h_[i] < 0) {
        h_[i] = text_[i].measure(width).h;
        if (!shape_[i].built()) text_[i].reset();   // measured only: no layout kept for a line off screen
    }
    return h_[i];
}

void SubLines::draw(Canvas& c, size_t i, float width, const Place& at, const Color& color) {
    if (has(i)) lyricsview::draw(c, text_[i], shape_[i], width, at, color);
}

void SubLines::drawFill(Canvas& c, size_t i, float width, const Place& at, std::span<const float> fill, const Color& sung,
                        const Color& rest, float feather) {
    if (has(i)) lyricsview::drawFill(c, text_[i], shape_[i], width, at, fill, sung, rest, feather);
}

gfx::TextLayout* SubLines::layout(size_t i, float width) { return has(i) ? text_[i].layout(width) : nullptr; }

uint32_t SubLines::length(size_t i) const { return has(i) ? static_cast<uint32_t>(text_[i].text().size()) : 0; }

void SubLines::release(size_t i) {
    if (i >= text_.size()) return;
    text_[i].reset();
    shape_[i].reset();
}

void drawInterludeDots(Canvas& c, const gfx::Rect& slot, gfx::TextAlign align, double clockMs, float progress,
                       const Color& activeColor, const Color& restColor, bool reducedMotion) {
    if (slot.empty() || std::max(activeColor.a, restColor.a) <= 0.001f) return;
    const float dotR = std::clamp(slot.h * 0.22f, 4.2f, 6.2f);
    const float step = dotR * 3.1f;
    float startX = slot.x + dotR;
    if (align == gfx::TextAlign::Center) startX = slot.cx() - step;
    else if (align == gfx::TextAlign::Trailing) startX = slot.right() - dotR - step * 2.f;
    const float cy = slot.cy();
    const float prog = std::clamp(progress, 0.f, 1.f);
    for (int k = 0; k < 3; ++k) {
        const float dotFill = std::clamp(prog * 3.f - static_cast<float>(k), 0.f, 1.f);
        const float wave = reducedMotion
                               ? 0.5f
                               : 0.5f + 0.5f * std::sin(static_cast<float>(clockMs * 0.0036) - static_cast<float>(k) * 0.9f);
        const float r = dotR * (reducedMotion ? 1.f : (0.78f + 0.34f * wave));
        const Color base = restColor.mulAlpha(reducedMotion ? 0.55f : (0.42f + 0.38f * wave));
        c.fillCircle({startX + step * static_cast<float>(k), cy}, r, Color::lerp(base, activeColor, dotFill));
    }
}

float progressiveBlurSigma(int line, int active, float emphasis, float clearAmount, bool reducedMotion) {
    if (reducedMotion || active < 0 || line == active) return 0.f;
    const int d = std::abs(line - active);
    const float base = d == 1 ? 0.9f : d == 2 ? 1.85f : 2.8f;
    const float s = base * (1.f - std::clamp(emphasis * 1.4f, 0.f, 1.f)) * (1.f - std::clamp(clearAmount, 0.f, 1.f));
    if (s < 0.35f) return 0.f;
    return std::round(s * 2.f) * 0.5f;
}

void BlurredLines::reset(size_t count) {
    entries_.assign(count, {});
}

void BlurredLines::release(size_t i) {
    if (i < entries_.size()) entries_[i] = {};
}

void BlurredLines::clear() {
    entries_.clear();
    entries_.shrink_to_fit();
}

float BlurredLines::draw(Canvas& c, size_t i, gfx::Text& text, float width, const Point& origin, float sigmaDip,
                         const Color& inkColor, float alpha, float drawScale, float anchorX) {
#ifdef ST_NATIVE_MAC
    if (i >= entries_.size() || sigmaDip < 0.35f || alpha <= 0.001f || width <= 0.f || text.empty()) return 1.f;
    constexpr float kCacheSigma = 2.5f;
    static double blurFrame = -1;
    static int blurBuilds = 0;
    if (ui::frame::now() != blurFrame) {
        blurFrame = ui::frame::now();
        blurBuilds = 0;
    }
    const float scale = c.scale();
    const uint64_t themeGen = gfx::Theme::get().generation();
    auto& e = entries_[i];
    const bool valid = e.bmp && std::abs(e.width - width) < 0.5f &&
                       std::abs(e.scale - scale) < 0.01f && e.themeGen == themeGen;
    if (!valid) {
        if (blurBuilds >= 4) {
            ui::frame::requestNext();
            return 1.f;
        }
        gfx::TextLayout* layout = text.layout(width);
        if (!layout) return 1.f;
        mac::BlurredLine bl;
        if (!mac::renderBlurredLine(layout, width, kCacheSigma, scale, inkColor, bl)) return 1.f;
        ++blurBuilds;
        e.bmp = std::move(bl.bmp);
        e.pad = bl.padDip;
        e.dipW = bl.dipW;
        e.dipH = bl.dipH;
        e.sigma = kCacheSigma;
        e.width = width;
        e.scale = scale;
        e.themeGen = themeGen;
    }
    const float mix = std::clamp(sigmaDip / kCacheSigma, 0.f, 1.f);
    const float ox = origin.x + anchorX * (1.f - drawScale) - e.pad * drawScale;
    const float oy = origin.y - e.pad * drawScale;
    c.drawBitmap(e.bmp.Get(), {ox, oy, e.dipW * drawScale, e.dipH * drawScale}, alpha * mix, gfx::Interp::Linear);
    return 1.f - mix;
#else
    (void)c, (void)i, (void)text, (void)width, (void)origin, (void)sigmaDip, (void)inkColor, (void)alpha,
        (void)drawScale, (void)anchorX;
    return 1.f;
#endif
}

float snap(const Canvas& c, float v) {
    const float s = c.scale();
    return std::round(v * s) / s;
}

float ceilPx(const Canvas& c, float v) {
    const float s = c.scale();
    return std::ceil(v * s - 1e-3f) / s;
}

int buildsThisFrame() { return g_budgetFrame == ui::frame::now() ? g_builds : 0; }

} // namespace st::app::lyricsview
