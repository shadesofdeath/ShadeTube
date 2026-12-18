#pragma once
// Immediate-mode drawing helpers used by every widget's paint(). Windows: over an ID2D1DeviceContext5 (Canvas_d2d.cpp;
// one reusable solid brush, effects created lazily and reused). Linux: over a cairo context on an image surface
// (Canvas_cairo.cpp; layers are cairo groups, blur and shadows are CPU box blurs of cached masks). Android (ST_SKIA):
// over an SkCanvas (Canvas_skia.cpp): the window's frames on the GPU, offscreen renders on the CPU.
#include "gfx/Bitmap.h"
#include "gfx/Device.h"
#include "gfx/Text.h"
#include "gfx/Types.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#ifdef ST_NATIVE_MAC
typedef struct CGContext* CGContextRef;
#elif !defined(_WIN32)
typedef struct _cairo cairo_t;
#endif
#ifdef ST_SKIA
class SkCanvas;
class SkPaint;
#endif

namespace st::gfx {

// Skeleton shimmer timing: one soft band crosses the window in kSkeletonSweepMs, then rests kSkeletonRestMs.
inline constexpr double kSkeletonSweepMs = 1400, kSkeletonRestMs = 500;
// The band's center (window DIPs, x) at `nowMs` for a window `width` DIPs wide; far left of 0 while resting.
// `bandW` receives its width (30 % of the window, 240..520 DIP). Pure (lists_test).
inline float skeletonBand(double nowMs, float width, float* bandW = nullptr) {
    const float w = std::clamp(width * 0.3f, 240.f, 520.f);
    if (bandW) *bandW = w;
    const double t = std::fmod(std::max(0.0, nowMs), kSkeletonSweepMs + kSkeletonRestMs);
    if (t >= kSkeletonSweepMs) return -w * 2.f;   // resting: left of the window
    const float u = static_cast<float>(t / kSkeletonSweepMs);
    return -w * 0.5f + (width + w) * u;   // from just left of the window to just past its right edge, linear
}

// How a bitmap is resampled (Canvas::drawBitmap).
enum class Interp { Nearest, Linear, Cubic, HighQuality };

// Polygons filled / outlined as one shape (the statistics' world map, app/WorldMapView): rings of points, each closed
// implicitly, holes by the even-odd rule. Made once in its own units, drawn at an offset and a uniform scale
// (Canvas::fillPath / strokePath). Windows keeps the Direct2D geometry it was drawn with (on the shared factory: it
// survives device losses); Linux replays the points into cairo's path. UI thread.
class Path {
public:
    Path() = default;
    explicit Path(std::vector<std::vector<Point>> rings) : rings_(std::move(rings)) {}
    Path(Path&&) noexcept = default;
    Path& operator=(Path&&) noexcept = default;
    Path(const Path&) = delete;
    Path& operator=(const Path&) = delete;
    const std::vector<std::vector<Point>>& rings() const { return rings_; }
    bool empty() const { return rings_.empty(); }

private:
    friend class Canvas;
    std::vector<std::vector<Point>> rings_;
#ifdef _WIN32
    mutable ComPtr<ID2D1PathGeometry> geometry_;   // made on the first draw
    mutable bool failed_ = false;
#endif
};

class Canvas {
public:
#ifdef _WIN32
    Canvas(ID2D1DeviceContext5* dc, float scale);
    ID2D1DeviceContext5* dc() const { return dc_; }
    // The canvas' shared solid brush set to `c` (valid until the next call that sets a color): for drawing straight on
    // dc() (gfx::TextShape).
    ID2D1SolidColorBrush* solid(const Color& c) { return brush(c); }
#elif defined(ST_NATIVE_MAC)
    Canvas(CGContextRef cg, float scale, Size size);
    CGContextRef cg() const { return cg_; }
#elif defined(ST_SKIA)
    // `canvas` draws in pixels; the canvas applies `scale` (pixels per DIP) itself. `size` = the target's size in DIPs.
    Canvas(SkCanvas* canvas, float scale, Size size);
    SkCanvas* sk() const { return sk_; }
    cairo_t* cr() const { return nullptr; }   // no cairo target: code that reads one back (Acrylic) does without
#else
    // `cr` draws on a surface whose device scale is 1 (pixels); the canvas applies `scale` (pixels per DIP) itself.
    // `size` = the target's size in DIPs.
    Canvas(cairo_t* cr, float scale, Size size);
    cairo_t* cr() const { return cr_; }
#endif
    ~Canvas();
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    float scale() const { return scale_; }
    // The target's size in DIPs (window space before any transform).
    Size targetSize() const;
    // The current transform (DIPs of the current local space -> the target's DIPs).
    Matrix transform() const;
    // Visible area in the CURRENT local coordinate space (clip + transforms applied), used to skip
    // off-screen work.
    const Rect& clip() const { return clips_.back().r; }

    // --- base surface ---------------------------------------------------------------------------
    // The window's base surface: bg.base, or on a window with a system backdrop (Mica, Window::setBackdrop) the
    // translucent bg.base tint the backdrop shows through. Everything else paints the same either way; opaque things
    // (cards, menus, Now Playing) stay opaque.
    void setTranslucent(bool on) { translucent_ = on; }
    bool translucent() const { return translucent_; }
    Color surface() const;
    // Covers r with the base surface, hiding what was painted there (sticky headers, the player bar). Opaque: a bg.base
    // fill. Translucent: the pixels are replaced rather than blended over, so the backdrop shows through exactly as
    // around it; `opacity` < 1 moves them only that far towards the surface (a fading sticky header).
    void fillSurface(const Rect& r, float opacity = 1.f);
    // Group opacity that fades linearly from `opacityFrom` at `from` to `opacityTo` at `to` (clamped beyond):
    // content that has to dissolve into a translucent surface instead of being covered by an opaque gradient.
    // Paired with popLayer().
    void pushFade(const Rect& bounds, Point from, Point to, float opacityFrom, float opacityTo);
    // Group opacity for content that is composited over the base surface as a whole (a page during a page transition).
    // The surface is already below the group, so inside it fillSurface() clears the pixels it covers to transparent
    // (and its partial opacity moves them that far towards transparent) instead of painting the surface a second time:
    // a sticky header keeps exactly the translucency around it. Paired with popLayer().
    void pushSurfaceGroup(float opacity);

    // --- shapes ---------------------------------------------------------------------------------
    void clear(const Color& c);
    void fillRect(const Rect& r, const Color& c);
    void fillRounded(const Rect& r, float radius, const Color& c);
    void fillPill(const Rect& r, const Color& c) { fillRounded(r, std::min(r.w, r.h) * 0.5f, c); }
    void fillCircle(Point center, float radius, const Color& c);
    void strokeRounded(const Rect& r, float radius, const Color& c, float width = 1.f);
    void strokePill(const Rect& r, const Color& c, float width = 1.f) {
        strokeRounded(r, std::min(r.w, r.h) * 0.5f, c, width);
    }
    void strokeCircle(Point center, float radius, const Color& c, float width = 1.f);
    // Crisp 1-physical-pixel-aligned hairlines.
    void hline(float x0, float x1, float y, const Color& c, float width = 1.f);
    void vline(float x, float y0, float y1, const Color& c, float width = 1.f);
    void line(Point a, Point b, const Color& c, float width = 1.f, bool roundCaps = true);
    void arc(Point center, float radius, float startDeg, float sweepDeg, const Color& c, float width);
    // Stroked polyline through `pts` (closed = back to the first point) with round caps and joins: glyphs drawn in
    // code (the player's play / pause morph) and the seek bar's wave.
    void polyline(const Point* pts, size_t count, const Color& c, float width, bool closed = false);
    // A Path's point p drawn at offset + p * scale. The outline's `width` is in DIPs (not scaled), with round joins.
    void fillPath(const Path& path, Point offset, float scale, const Color& c);
    void strokePath(const Path& path, Point offset, float scale, const Color& c, float width = 1.f);
    void fillLinearGradient(const Rect& r, Point from, Point to, const Color& a, const Color& b);
    // r filled with a linear gradient from `from` to `to` through `count` stops (offset 0..1, ascending; colour): the
    // edge light's beam (app/EdgeLightUi). At most 32 stops are used. Direct2D keeps the last few stop sets made (a
    // texture each), so the same stops every frame make none.
    void fillLinearGradient(const Rect& r, Point from, Point to, const std::pair<float, Color>* stops, size_t count);
    void fillRadialGradient(const Rect& r, Point center, float radius, const Color& inner, const Color& outer);

    // --- text -----------------------------------------------------------------------------------
    // Draws text at (x, y) = top-left of the layout box.
    void text(TextLayout* layout, float x, float y, const Color& c);
    void text(Text& t, const Rect& r, const Color& c, VAlign valign = VAlign::Top);
    // One-shot text (creates a layout; prefer Text for anything drawn every frame).
    void text(std::wstring_view s, const TextStyle& style, const Rect& r, const Color& c,
              TextAlign align = TextAlign::Leading, VAlign valign = VAlign::Top);

    // --- icons & images -------------------------------------------------------------------------
    void icon(std::string_view name, const Rect& r, const Color& c);
    void iconColored(std::string_view name, const Rect& r, float opacity = 1.f);
    // A multi-color SVG with the color `key` swapped for `color` (gfx::Icons::drawRecolored: the logo mark's accent).
    void iconRecolored(std::string_view name, const Rect& r, const Color& key, const Color& color);
    // Draws a bitmap covering r (center-crop), clipped to a rounded rect / circle.
    void image(Bitmap* bmp, const Rect& r, float radius = 0, float opacity = 1.f);
    void imageCircle(Bitmap* bmp, const Rect& r, float opacity = 1.f);
    // The bitmap's pixels `src` (all when nullptr) stretched over `dst`.
    void drawBitmap(Bitmap* bmp, const Rect& dst, float opacity = 1.f, Interp interp = Interp::Linear,
                    const Rect* src = nullptr);
    // `r` filled with `tile` repeated (a noise / grain texture: one texel per device pixel at tileScale 1).
    void fillTiled(const Rect& r, Bitmap* tile, float opacity = 1.f);
    // Skeleton block: skeleton.base, plus the shimmer band at `nowMs` (< 0: static, reduced motion). The band lives in
    // window space (skeletonBand), so every block on screen shimmers in step. Callers in the app use
    // ui::paintSkeleton (gate + repaint pacing).
    void skeleton(const Rect& r, float radius, double nowMs);

    // --- effects --------------------------------------------------------------------------------
    // Soft shadow/glow of a rounded rect (Direct2D Shadow effect over a cached mask).
    void shadow(const Rect& r, float radius, float blur, float offsetY, const Color& c);
    // Blurred, saturated, scaled copy of an image filling r (Now Playing backdrop). Cheap when cached
    // by the caller via drawBlurred into its own bitmap - see BackdropCache.
    void blurredImage(Bitmap* bmp, const Rect& r, float blurDip, float scale, float saturation);

    // --- state stack ----------------------------------------------------------------------------
    void pushClip(const Rect& r);        // axis-aligned, cheap
    void popClip();
    void pushRoundedClip(const Rect& r, float radius);   // layer-based
    void popLayer();
    void pushOpacity(float opacity);     // layer-based group opacity
    void pushTransform(const Matrix& m);      // multiplied with the current transform
    void popTransform();
    // Scale around a point (press/hover micro-interactions).
    void pushScale(float s, Point center);

#ifndef _WIN32
    // Linux only: a layout drawn with a horizontal gradient from `a` at layout x `x0` to `b` at `x1` (the karaoke fill),
    // its top-left at `origin` (not snapped).
    void textGradient(TextLayout* layout, Point origin, float x0, float x1, const Color& a, const Color& b);
    // Linux only: a layout drawn at `origin` without snapping to whole pixels (under a scale transform).
    void textUnsnapped(TextLayout* layout, Point origin, const Color& c);
    // Linux only: r filled with a linear gradient from `from` to `to` through `stops` (offset 0..1, color).
    void fillLinearGradient(const Rect& r, Point from, Point to, std::initializer_list<std::pair<float, Color>> stops);
#endif

private:
#ifdef _WIN32
    ID2D1SolidColorBrush* brush(const Color& c);

    ID2D1DeviceContext5* dc_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    std::vector<D2D1_MATRIX_3X2_F> transforms_;
#else
    void applyMatrix();
    void popLayerNow();
#ifdef ST_NATIVE_MAC
    void setSource(const Color& c);
    void drawLayout(TextLayout* layout, float x, float y, bool snapLines = false);
    CGContextRef cg_;
    float baseCTM_[6]{};
    std::vector<Matrix> clipMatrices_;
#elif defined(ST_SKIA)
    // `paint` colors the glyphs (a run with a color of its own keeps the paint's shader, if any, and alpha).
    void drawLayout(TextLayout* layout, float x, float y, bool snapLines, const SkPaint& paint);
    SkCanvas* sk_;
#else
    void setSource(const Color& c);
    void drawLayout(TextLayout* layout, float x, float y, bool snapLines = false);
    cairo_t* cr_;
#endif
    Size size_;
    Matrix current_;                   // DIPs -> target DIPs
    std::vector<Matrix> transforms_;
    struct Layer {
        int kind;                      // 0 clip only (rounded), 1 group with opacity, 2 group with a fade mask
        float opacity;
        Point from, to;
        float opacityFrom, opacityTo;
        Matrix at;                     // the transform the layer was pushed under (its fade points' space)
#ifdef ST_NATIVE_MAC
        CGContextRef prevCg = nullptr;
        float prevBaseCTM[6]{};
        int offX = 0, offY = 0, offW = 0, offH = 0;
        std::unique_ptr<std::vector<uint8_t>> offBuf;
#endif
    };
    std::vector<Layer> layers_;
    std::vector<uint8_t> saves_;       // cairo/CG save stack in push order: 0 an axis clip, 1 a layer
#endif
    float scale_;
    struct ClipEntry {
        Rect r;
        bool axisClip;   // true: PushAxisAlignedClip, false: transform push
    };
    std::vector<ClipEntry> clips_;
    int layerDepth_ = 0;
    std::vector<int> surfaceGroups_;   // layerDepth_ of each open pushSurfaceGroup()
    bool translucent_ = false;
};

// Draws into a bitmap of its own (share cards, screenshots, tests): begin() returns a Canvas whose DIPs are `scale`
// pixels each, cleared to transparent; end() finishes it. Then the result can be drawn (bitmap()) or read (pixels()).
// UI thread. Windows: a target bitmap on the shared device's resource context.
class Offscreen {
public:
    Offscreen(int widthPx, int heightPx, float scale);
    ~Offscreen();
    Offscreen(const Offscreen&) = delete;
    Offscreen& operator=(const Offscreen&) = delete;
    Canvas* begin();   // nullptr on failure
    bool end();        // false: the drawing failed (device trouble)
    BitmapPtr bitmap() const;
    bool pixels(Pixels& out) const;
    int width() const { return w_; }
    int height() const { return h_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int w_, h_;
    float scale_;
};

} // namespace st::gfx
