#include "gfx/Canvas.h"

// The Canvas over Skia (Android, ST_SKIA). The window's frames draw on the GPU (ui/Window_android.cpp: a Ganesh
// surface on the activity's EGL context), offscreen renders on the CPU (a raster surface over the bitmap's pixels).
// The structure is Canvas_cairo.cpp's, call for call: the canvas keeps its own transform (DIPs of the current local
// space -> the target's DIPs) and sets Skia's matrix to it times the scale factor; axis clips and layers map onto
// Skia's save stack in the same LIFO order, and after every restore the canvas's transform is applied again.
//
// What stays as on Linux:
// - Bitmaps are cairo image surfaces (gfx/Bitmap.h): each is wrapped once as an SkImage over its pixels (no copy;
//   again after markDirty()), which Skia uploads once and keeps as a texture while the image lives.
// - Text is laid out by Pango (gfx/Text_pango.cpp); its shaped glyph runs are drawn here from the same font files at
//   the same variation coordinates (an SkTypeface per Pango font).
// - Icons are librsvg's cached rasters (gfx/Icons_rsvg.cpp), the Now Playing blur the same cached CPU blur.
// Shadows are Skia's blur mask filter on a rounded rect (an analytic shader on the GPU).

#include "gfx/Blur.h"
#include "gfx/Icons.h"
#include "gfx/Theme.h"

#include "include/core/SkCanvas.h"
#include "include/core/SkColorFilter.h"
#include "include/core/SkFont.h"
#include "include/core/SkFontArguments.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkImage.h"
#include "include/core/SkBlurTypes.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkRRect.h"
#include "include/core/SkStream.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTypeface.h"
#include "include/effects/SkGradient.h"
#include "include/ports/SkFontMgr_empty.h"

#include <cairo.h>
#include <fontconfig/fontconfig.h>
#include <hb-ot.h>
#include <hb.h>
#include <pango/pango.h>
#include <pango/pangofc-font.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>
#include <string>
#include <unordered_map>

namespace st::gfx {

namespace {

SkColor4f toSk(const Color& c) { return {c.r, c.g, c.b, std::clamp(c.a, 0.f, 1.f)}; }
SkRect toSk(const Rect& r) { return SkRect::MakeXYWH(r.x, r.y, r.w, r.h); }

SkPaint fillPaint(const Color& c) {
    SkPaint p(toSk(c));
    p.setAntiAlias(true);
    return p;
}

SkPaint strokePaint(const Color& c, float width, bool round = true) {
    SkPaint p = fillPaint(c);
    p.setStyle(SkPaint::kStroke_Style);
    p.setStrokeWidth(width);
    p.setStrokeCap(round ? SkPaint::kRound_Cap : SkPaint::kButt_Cap);
    p.setStrokeJoin(round ? SkPaint::kRound_Join : SkPaint::kMiter_Join);
    return p;
}

SkRRect rounded(const Rect& r, float radius) {
    const float rad = std::min({radius, r.w * 0.5f, r.h * 0.5f});
    return rad <= 0.01f ? SkRRect::MakeRect(toSk(r)) : SkRRect::MakeRectXY(toSk(r), rad, rad);
}

sk_sp<SkShader> linear(Point from, Point to, const std::pair<float, Color>* stops, size_t count) {
    count = std::min<size_t>(count, 32);
    SkColor4f colors[32];
    float pos[32];
    for (size_t i = 0; i < count; ++i) {
        colors[i] = toSk(stops[i].second);
        pos[i] = stops[i].first;
    }
    const SkPoint pts[2] = {{from.x, from.y}, {to.x, to.y}};
    // Interpolated unpremultiplied, as cairo (pixman) and Direct2D.
    return SkShaders::LinearGradient(pts, SkGradient({{colors, count}, {pos, count}, SkTileMode::kClamp}, {}));
}

sk_sp<SkShader> linear(Point from, Point to, const Color& a, const Color& b) {
    const std::pair<float, Color> stops[] = {{0.f, a}, {1.f, b}};
    return linear(from, to, stops, 2);
}

SkSamplingOptions samplingOf(Interp i) {
    switch (i) {
        case Interp::Nearest: return SkSamplingOptions(SkFilterMode::kNearest);
        case Interp::Linear: return SkSamplingOptions(SkFilterMode::kLinear);
        case Interp::Cubic: return SkSamplingOptions(SkCubicResampler::Mitchell());
        case Interp::HighQuality: break;
    }
    return SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear);
}

// Smooth when drawn smaller (a cover in a list): cairo's GOOD filter is a box filter there.
const SkSamplingOptions kSmooth(SkFilterMode::kLinear, SkMipmapMode::kLinear);

// ---- bitmaps as images ------------------------------------------------------------------------------------------
// An SkImage over a cairo image surface's pixels (no copy): A8 -> alpha, ARGB32 -> premultiplied BGRA, RGB24 -> opaque.
sk_sp<SkImage> wrapImpl(cairo_surface_t* s) {
    if (!s || cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) return nullptr;
    cairo_surface_flush(s);
    const int w = cairo_image_surface_get_width(s), h = cairo_image_surface_get_height(s);
    SkColorType ct = kBGRA_8888_SkColorType;
    SkAlphaType at = kPremul_SkAlphaType;
    switch (cairo_image_surface_get_format(s)) {
        case CAIRO_FORMAT_A8: ct = kAlpha_8_SkColorType; break;
        case CAIRO_FORMAT_RGB24: at = kOpaque_SkAlphaType; break;
        case CAIRO_FORMAT_ARGB32: break;
        default: return nullptr;
    }
    const SkPixmap pm(SkImageInfo::Make(w, h, ct, at), cairo_image_surface_get_data(s),
                      static_cast<size_t>(cairo_image_surface_get_stride(s)));
    // The surface outlives the image: held until the release proc runs (an image Skia still uploads keeps it).
    cairo_surface_reference(s);
    return SkImages::RasterFromPixmap(
        pm, [](const void*, void* ctx) { cairo_surface_destroy(static_cast<cairo_surface_t*>(ctx)); }, s);
}

// One image per bitmap, made again when its pixels change (Bitmap::generation); dropped as the bitmap goes, so the
// cache keeps no bitmap alive (Offscreen reuses a bitmap's surface when it is the only owner).
struct ImageEntry {
    uint32_t generation = 0;
    sk_sp<SkImage> image;
};
std::mutex g_imagesLock;
std::unordered_map<const Bitmap*, ImageEntry> g_images;

sk_sp<SkImage> imageOf(Bitmap* b) {
    if (!b) return nullptr;
    static const bool hooked = [] {
        Bitmap::destroyed = [](Bitmap* gone) {
            sk_sp<SkImage> drop;   // released outside the lock
            std::lock_guard lock(g_imagesLock);
            if (auto it = g_images.find(gone); it != g_images.end()) {
                drop = std::move(it->second.image);
                g_images.erase(it);
            }
        };
        return true;
    }();
    (void)hooked;
    std::lock_guard lock(g_imagesLock);
    ImageEntry& e = g_images[b];
    if (!e.image || e.generation != b->generation()) {
        e.image = wrapImpl(b->surface());
        e.generation = b->generation();
    }
    return e.image;
}

// ---- fonts --------------------------------------------------------------------------------------------------------
// A Pango font as a Skia typeface: its file, collection index and variation coordinates (Pango's weight / optical size
// through the variable axes), and its size in DIPs. Kept per font (Pango keeps its fonts for the process).
struct Face {
    sk_sp<SkTypeface> typeface;
    float size = 0;
    bool embolden = false;
};
std::unordered_map<PangoFont*, Face> g_faces;

sk_sp<SkFontMgr> fontMgr() {
    static sk_sp<SkFontMgr> mgr = SkFontMgr_New_Custom_Empty();   // typefaces from files only (FreeType)
    return mgr;
}

const Face& faceOf(PangoFont* font) {
    if (auto it = g_faces.find(font); it != g_faces.end()) return it->second;
    g_object_ref(font);
    Face f;
    if (PangoFontDescription* d = pango_font_describe_with_absolute_size(font)) {
        f.size = static_cast<float>(pango_font_description_get_size(d)) / PANGO_SCALE;
        pango_font_description_free(d);
    }
    if (PANGO_IS_FC_FONT(font)) {
        FcPattern* pat = pango_fc_font_get_pattern(PANGO_FC_FONT(font));
        FcChar8* file = nullptr;
        int index = 0;
        FcBool bold = FcFalse;
        if (pat && FcPatternGetString(pat, FC_FILE, 0, &file) == FcResultMatch) {
            FcPatternGetInteger(pat, FC_INDEX, 0, &index);
            FcPatternGetBool(pat, FC_EMBOLDEN, 0, &bold);
            f.embolden = bold;
            SkFontArguments args;
            args.setCollectionIndex(index & 0xFFFF);   // the high bits: a named instance (the coordinates say it)
            std::vector<SkFontArguments::VariationPosition::Coordinate> coords;
            hb_font_t* hb = pango_font_get_hb_font(font);
            unsigned n = 0;
            const float* design = hb ? hb_font_get_var_coords_design(hb, &n) : nullptr;
            if (design && n > 0) {
                hb_face_t* face = hb_font_get_face(hb);
                unsigned count = hb_ot_var_get_axis_count(face);
                std::vector<hb_ot_var_axis_info_t> axes(count);
                hb_ot_var_get_axis_infos(face, 0, &count, axes.data());
                for (unsigned i = 0; i < std::min(n, count); ++i) coords.push_back({axes[i].tag, design[i]});
            }
            args.setVariationDesignPosition({coords.data(), static_cast<int>(coords.size())});
            f.typeface = fontMgr()->makeFromStream(SkStream::MakeFromFile(reinterpret_cast<const char*>(file)), args);
        }
    }
    return g_faces.emplace(font, std::move(f)).first->second;
}

// A run's own color (search highlights: TextLayout::emphasize), if it has one.
bool runColor(const PangoItem* item, SkColor4f& out) {
    bool has = false;
    for (GSList* a = item->analysis.extra_attrs; a; a = a->next) {
        const auto* attr = static_cast<const PangoAttribute*>(a->data);
        if (attr->klass->type == PANGO_ATTR_FOREGROUND) {
            const PangoColor& c = reinterpret_cast<const PangoAttrColor*>(attr)->color;
            out.fR = c.red / 65535.f;
            out.fG = c.green / 65535.f;
            out.fB = c.blue / 65535.f;
            has = true;
        } else if (attr->klass->type == PANGO_ATTR_FOREGROUND_ALPHA) {
            out.fA = reinterpret_cast<const PangoAttrInt*>(attr)->value / 65535.f;
        }
    }
    return has;
}

// ---- blurred images -----------------------------------------------------------------------------------------------
// blurredImage(): Canvas_cairo's: computed on the CPU at a reduced size and kept while nothing changes.
struct BlurEntry {
    BitmapPtr source;    // held: its address stays unique while cached
    int w = 0, h = 0;    // work size
    float cover = 0, blur = 0, saturation = 0, factor = 1;
    sk_sp<SkImage> result;
};
std::vector<BlurEntry> g_blurs;   // a few, most recent first

} // namespace

// Icons_rsvg.cpp's rasters as images.
sk_sp<SkImage> wrapSurface(cairo_surface_t* s) { return wrapImpl(s); }

Canvas::Canvas(SkCanvas* canvas, float scale, Size size) : sk_(canvas), size_(size), scale_(scale) {
    clips_.push_back({{0, 0, size.w, size.h}, false});
    applyMatrix();
}

Canvas::~Canvas() {
    while (!saves_.empty()) {
        if (saves_.back() == 0) {
            sk_->restore();
            saves_.pop_back();
        } else {
            popLayerNow();
        }
    }
    clips_.resize(1);
    transforms_.clear();
    current_ = Matrix::Identity();
    applyMatrix();
}

Size Canvas::targetSize() const { return size_; }
Matrix Canvas::transform() const { return current_; }

void Canvas::applyMatrix() {
    const Matrix& t = current_;
    const float det = t._11 * t._22 - t._12 * t._21;
    const float s = scale_;
    if (!(std::abs(det) > 1e-12f) || !std::isfinite(det) || !std::isfinite(t._31) || !std::isfinite(t._32)) {
        // A singular transform (a scale animated through 0) draws (almost) nothing, as on the other platforms.
        sk_->setMatrix(SkMatrix::MakeAll(1e-4f, 0, std::isfinite(t._31) ? t._31 * s : 0, 0, 1e-4f,
                                         std::isfinite(t._32) ? t._32 * s : 0, 0, 0, 1));
        return;
    }
    sk_->setMatrix(SkMatrix::MakeAll(t._11 * s, t._21 * s, t._31 * s, t._12 * s, t._22 * s, t._32 * s, 0, 0, 1));
}

void Canvas::clear(const Color& c) { sk_->drawColor(toSk(c), SkBlendMode::kSrc); }

Color Canvas::surface() const { return translucent_ ? colors().bgBackdrop : colors().bgBase; }

void Canvas::fillSurface(const Rect& r, float opacity) {
    if (!surfaceGroups_.empty()) {   // the surface is below the group: make these pixels transparent (by `opacity`)
        if (r.empty() || opacity <= 0.001f) return;
        SkPaint p(SkColor4f{0, 0, 0, std::min(opacity, 1.f)});
        p.setBlendMode(opacity >= 0.999f ? SkBlendMode::kClear : SkBlendMode::kDstOut);
        sk_->drawRect(toSk(r), p);
        return;
    }
    if (!translucent_) return fillRect(r, colors().bgBase.mulAlpha(opacity));
    if (r.empty() || opacity <= 0.001f) return;
    const Color s = colors().bgBackdrop;
    if (opacity >= 0.999f) {
        SkPaint p(toSk(s));
        p.setBlendMode(SkBlendMode::kSrc);
        sk_->drawRect(toSk(r), p);
    } else {   // (1 - t) * dst + t * surface
        SkPaint out(SkColor4f{0, 0, 0, opacity});
        out.setBlendMode(SkBlendMode::kDstOut);
        sk_->drawRect(toSk(r), out);
        SkPaint add(toSk(s.mulAlpha(opacity)));
        add.setBlendMode(SkBlendMode::kPlus);
        sk_->drawRect(toSk(r), add);
    }
}

void Canvas::pushFade(const Rect& bounds, Point from, Point to, float opacityFrom, float opacityTo) {
    sk_->save();
    sk_->clipRect(toSk(bounds));
    sk_->saveLayer(nullptr, nullptr);
    layers_.push_back({2, 1.f, from, to, opacityFrom, opacityTo, current_});
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::fillRect(const Rect& r, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    sk_->drawRect(toSk(r), fillPaint(c));
}

void Canvas::fillRounded(const Rect& r, float radius, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    if (radius <= 0.01f) return fillRect(r, c);
    sk_->drawRRect(rounded(r, radius), fillPaint(c));
}

void Canvas::fillCircle(Point p, float radius, const Color& c) {
    if (c.a <= 0.001f || radius <= 0) return;
    sk_->drawCircle(p.x, p.y, radius, fillPaint(c));
}

void Canvas::strokeRounded(const Rect& r, float radius, const Color& c, float width) {
    if (c.a <= 0.001f || r.empty()) return;
    // Stroke centered on a half-pixel inset so 1px borders stay crisp.
    const float inset = width * 0.5f;
    sk_->drawRRect(rounded(r.inset(inset), std::max(0.f, radius - inset)), strokePaint(c, width));
}

void Canvas::strokeCircle(Point p, float radius, const Color& c, float width) {
    if (c.a <= 0.001f) return;
    sk_->drawCircle(p.x, p.y, std::max(0.f, radius - width * 0.5f), strokePaint(c, width));
}

void Canvas::hline(float x0, float x1, float y, const Color& c, float width) {
    const float px = 1.f / scale_;
    const float h = std::max(px, std::round(width * scale_) / scale_);
    const float yy = std::floor(y * scale_) / scale_;
    fillRect({x0, yy, x1 - x0, h}, c);
}

void Canvas::vline(float x, float y0, float y1, const Color& c, float width) {
    const float px = 1.f / scale_;
    const float w = std::max(px, std::round(width * scale_) / scale_);
    const float xx = std::floor(x * scale_) / scale_;
    fillRect({xx, y0, w, y1 - y0}, c);
}

void Canvas::line(Point a, Point b, const Color& c, float width, bool roundCaps) {
    if (c.a <= 0.001f || width <= 0) return;
    sk_->drawLine(a.x, a.y, b.x, b.y, strokePaint(c, width, roundCaps));
}

void Canvas::arc(Point center, float radius, float startDeg, float sweepDeg, const Color& c, float width) {
    if (std::abs(sweepDeg) < 0.1f || c.a <= 0.001f) return;
    const SkRect oval = SkRect::MakeLTRB(center.x - radius, center.y - radius, center.x + radius, center.y + radius);
    sk_->drawArc(oval, startDeg - 90.f, sweepDeg, false, strokePaint(c, width));
}

void Canvas::polyline(const Point* pts, size_t count, const Color& c, float width, bool closed) {
    if (count < 2 || c.a <= 0.001f || width <= 0) return;
    SkPathBuilder b;
    b.moveTo(pts[0].x, pts[0].y);
    for (size_t i = 1; i < count; ++i) b.lineTo(pts[i].x, pts[i].y);
    if (closed) b.close();
    sk_->drawPath(b.detach(), strokePaint(c, width));
}

namespace {
// The Path's rings at offset + p * scale (outline widths stay in DIPs).
SkPath pathRings(const Path& path, Point offset, float scale) {
    SkPathBuilder b(SkPathFillType::kEvenOdd);
    for (const auto& ring : path.rings()) {
        if (ring.size() < 2) continue;
        b.moveTo(offset.x + ring[0].x * scale, offset.y + ring[0].y * scale);
        for (size_t i = 1; i < ring.size(); ++i) b.lineTo(offset.x + ring[i].x * scale, offset.y + ring[i].y * scale);
        b.close();
    }
    return b.detach();
}
} // namespace

void Canvas::fillPath(const Path& path, Point offset, float scale, const Color& c) {
    if (c.a <= 0.001f || !(scale > 0) || path.empty()) return;
    sk_->drawPath(pathRings(path, offset, scale), fillPaint(c));
}

void Canvas::strokePath(const Path& path, Point offset, float scale, const Color& c, float width) {
    if (c.a <= 0.001f || !(scale > 0) || width <= 0 || path.empty()) return;
    sk_->drawPath(pathRings(path, offset, scale), strokePaint(c, width));
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const Color& a, const Color& b) {
    if (r.empty()) return;
    SkPaint p;
    p.setShader(linear(from, to, a, b));
    sk_->drawRect(toSk(r), p);
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, std::initializer_list<std::pair<float, Color>> stops) {
    fillLinearGradient(r, from, to, stops.begin(), stops.size());
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const std::pair<float, Color>* stops, size_t count) {
    if (r.empty() || !stops || count == 0) return;
    SkPaint p;
    p.setShader(linear(from, to, stops, count));
    sk_->drawRect(toSk(r), p);
}

void Canvas::fillRadialGradient(const Rect& r, Point c, float radius, const Color& inner, const Color& outer) {
    if (r.empty() || radius <= 0) return;
    const SkColor4f colors[2] = {toSk(inner), toSk(outer)};
    SkPaint p;
    p.setShader(SkShaders::RadialGradient({c.x, c.y}, radius, SkGradient({colors, SkTileMode::kClamp}, {})));
    sk_->drawRect(toSk(r), p);
}

// --- text ----------------------------------------------------------------------------------------

void Canvas::drawLayout(TextLayout* layout, float x, float y, bool snapLines, const SkPaint& paint) {
    const float lh = layout->lineHeight(), base = layout->baseline();
    const auto& lines = layout->lines();
    // Each line's baseline on a whole device pixel (as Direct2D and Canvas_cairo), under an axis-aligned transform.
    const SkMatrix m = sk_->getTotalMatrix();
    const bool snap = snapLines && m.getSkewX() == 0 && m.getSkewY() == 0 && m.getScaleY() > 0;
    const Rect& vis = clips_.back().r;
    std::vector<SkGlyphID> ids;
    std::vector<SkPoint> pos;
    for (size_t i = 0; i < lines.size(); ++i) {
        const float top = y + lh * static_cast<float>(i);
        if (top > vis.bottom() + lh * 2 || top + lh * 2 < vis.y) continue;   // outside the visible area
        const float bx = x + lines[i].x;
        float by = top + base;
        if (snap) by = (std::round(by * m.getScaleY() + m.getTranslateY()) - m.getTranslateY()) / m.getScaleY();
        int pen = 0;   // Pango units from the line's origin
        for (GSList* l = static_cast<PangoLayoutLine*>(lines[i].line)->runs; l; l = l->next) {
            const auto* run = static_cast<const PangoGlyphItem*>(l->data);
            const PangoGlyphString* gs = run->glyphs;
            ids.clear();
            pos.clear();
            for (int g = 0; g < gs->num_glyphs; ++g) {
                const PangoGlyphInfo& gi = gs->glyphs[g];
                if (gi.glyph != PANGO_GLYPH_EMPTY && !(gi.glyph & PANGO_GLYPH_UNKNOWN_FLAG)) {
                    ids.push_back(static_cast<SkGlyphID>(gi.glyph));
                    pos.push_back({static_cast<float>(pen + gi.geometry.x_offset) / PANGO_SCALE,
                                   static_cast<float>(gi.geometry.y_offset) / PANGO_SCALE});
                }
                pen += gi.geometry.width;
            }
            if (ids.empty()) continue;
            const Face& face = faceOf(run->item->analysis.font);
            if (!face.typeface) continue;
            SkFont font(face.typeface, face.size);
            font.setEdging(SkFont::Edging::kAntiAlias);   // grayscale, as Linux
            font.setHinting(SkFontHinting::kNone);        // unhinted at fractional positions (Text_pango.cpp)
            font.setSubpixel(true);
            font.setLinearMetrics(true);
            font.setEmbolden(face.embolden);
            SkColor4f own = paint.getColor4f();
            if (runColor(run->item, own)) {
                SkPaint p(paint);
                p.setColor4f(own);
                sk_->drawGlyphs(ids, pos, {bx, by}, font, p);
            } else {
                sk_->drawGlyphs(ids, pos, {bx, by}, font, paint);
            }
        }
    }
}

void Canvas::text(TextLayout* layout, float x, float y, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    // Snap the origin to whole pixels: sharper glyphs and no shimmer while scrolling.
    x = std::round(x * scale_) / scale_;
    y = std::round(y * scale_) / scale_;
    drawLayout(layout, x, y, true, fillPaint(c));
}

void Canvas::textUnsnapped(TextLayout* layout, Point origin, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    drawLayout(layout, origin.x, origin.y, false, fillPaint(c));
}

void Canvas::textGradient(TextLayout* layout, Point origin, float x0, float x1, const Color& a, const Color& b) {
    if (!layout) return;
    SkPaint p;
    p.setAntiAlias(true);
    p.setShader(linear({origin.x + x0, 0}, {origin.x + x1, 0}, a, b));
    drawLayout(layout, origin.x, origin.y, false, p);
}

void Canvas::text(Text& t, const Rect& r, const Color& c, VAlign valign) {
    if (t.empty() || r.w <= 0) return;
    auto* l = t.layout(r.w);
    if (!l) return;
    float y = r.y;
    if (valign != VAlign::Top) {
        const TextMetrics m = textMetrics(l);
        y = valign == VAlign::Center ? r.y + (r.h - m.height) * 0.5f : r.bottom() - m.height;
    }
    text(l, r.x, y, c);
}

void Canvas::text(std::wstring_view s, const TextStyle& style, const Rect& r, const Color& c, TextAlign align,
                  VAlign valign) {
    TextOptions o;
    o.align = align;
    auto l = sharedLayout(s, style, r.w, o);
    if (!l) return;
    float y = r.y;
    if (valign != VAlign::Top) {
        const TextMetrics m = textMetrics(l.Get());
        y = valign == VAlign::Center ? r.y + (r.h - m.height) * 0.5f : r.bottom() - m.height;
    }
    text(l.Get(), r.x, y, c);
}

// --- icons & images -------------------------------------------------------------------------------

void Canvas::icon(std::string_view name, const Rect& r, const Color& c) { Icons::draw(sk_, name, r, c, scale_); }

void Canvas::iconColored(std::string_view name, const Rect& r, float opacity) {
    Icons::drawColored(sk_, name, r, scale_, opacity);
}

void Canvas::iconRecolored(std::string_view name, const Rect& r, const Color& key, const Color& color) {
    Icons::drawRecolored(sk_, name, r, scale_, key, color);
}

void Canvas::image(Bitmap* bmp, const Rect& r, float radius, float opacity) {
    if (!bmp || r.empty() || opacity <= 0.001f) return;
    const auto sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;
    sk_sp<SkImage> img = imageOf(bmp);
    if (!img) return;
    // Center-crop source to the destination aspect.
    const float dstAspect = r.w / r.h, srcAspect = sz.width / sz.height;
    Rect src{0, 0, sz.width, sz.height};
    if (srcAspect > dstAspect) {
        src.w = sz.height * dstAspect;
        src.x = (sz.width - src.w) * 0.5f;
    } else if (srcAspect < dstAspect) {
        src.h = sz.width / dstAspect;
        src.y = (sz.height - src.h) * 0.5f;
    }
    SkPaint p;
    p.setAlphaf(opacity);
    p.setAntiAlias(true);
    if (radius > 0.5f) {
        sk_->save();
        sk_->clipRRect(rounded(r, radius), true);
        sk_->drawImageRect(img, toSk(src), toSk(r), kSmooth, &p, SkCanvas::kFast_SrcRectConstraint);
        sk_->restore();
        applyMatrix();
    } else {
        sk_->drawImageRect(img, toSk(src), toSk(r), kSmooth, &p, SkCanvas::kFast_SrcRectConstraint);
    }
}

void Canvas::imageCircle(Bitmap* bmp, const Rect& r, float opacity) {
    if (!bmp) return;
    image(bmp, r, std::min(r.w, r.h) * 0.5f, opacity);
}

void Canvas::drawBitmap(Bitmap* bmp, const Rect& dst, float opacity, Interp interp, const Rect* src) {
    if (!bmp || dst.empty() || opacity <= 0.001f) return;
    const auto sz = bmp->GetSize();
    const Rect s = src ? *src : Rect{0, 0, sz.width, sz.height};
    if (s.w <= 0 || s.h <= 0) return;
    sk_sp<SkImage> img = imageOf(bmp);
    if (!img) return;
    SkPaint p;
    p.setAlphaf(opacity);
    sk_->drawImageRect(img, toSk(s), toSk(dst), samplingOf(interp), &p, SkCanvas::kFast_SrcRectConstraint);
}

void Canvas::fillTiled(const Rect& r, Bitmap* tile, float opacity) {
    if (!tile || r.empty() || opacity <= 0.001f) return;
    sk_sp<SkImage> img = imageOf(tile);
    if (!img) return;
    const SkMatrix texel = SkMatrix::Scale(1.f / scale_, 1.f / scale_);   // one texel per device pixel
    SkPaint p;
    p.setAlphaf(opacity);
    p.setShader(img->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, SkSamplingOptions(SkFilterMode::kNearest), &texel));
    sk_->drawRect(toSk(r), p);
}

void Canvas::skeleton(const Rect& r, float radius, double nowMs) {
    const auto& c = colors();
    fillRounded(r, radius, c.skeletonBase);
    if (nowMs < 0) return;   // static (reduced motion)
    // The band lives in window space, so every placeholder on screen shimmers in step.
    float bandW = 0;
    const float wx = skeletonBand(nowMs, size_.w, &bandW);
    const Matrix& m = current_;
    const float sx = std::abs(m._11) > 1e-4f ? m._11 : 1.f;
    const float cx = (wx - m._31) / sx, half = bandW * 0.5f / sx;
    if (cx + half < r.x || cx - half > r.right()) return;   // the band is elsewhere
    const std::pair<float, Color> stops[] = {
        {0.f, c.skeletonBase.withAlpha(0)}, {0.5f, c.skeletonShine.mulAlpha(0.6f)}, {1.f, c.skeletonBase.withAlpha(0)}};
    SkPaint p;
    p.setAntiAlias(true);
    p.setShader(linear({cx - half, 0}, {cx + half, 0}, stops, 3));
    sk_->drawRRect(rounded(r, radius), p);
}

// --- effects ---------------------------------------------------------------------------------------

void Canvas::shadow(const Rect& r, float radius, float blur, float offsetY, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    SkPaint p = fillPaint(c);
    // Standard deviation blur / 3 DIPs, as Direct2D's Shadow effect and Canvas_cairo's masks.
    if (blur > 0) p.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, blur / 3.f));
    sk_->drawRRect(rounded(r.offset(0, offsetY), radius), p);
}

void Canvas::blurredImage(Bitmap* bmp, const Rect& r, float blurDip, float scale, float saturation) {
    if (!bmp || r.empty()) return;
    const auto sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;
    const float cover = std::max(r.w / sz.width, r.h / sz.height) * scale;
    // Work at a size where the blur is ~4 px: the result is smooth, so drawing it scaled up loses nothing.
    const float sigmaPx = blurDip / 3.f * scale_;
    const float factor = std::max(1.f, sigmaPx / 4.f);
    const int ww = std::max(1, static_cast<int>(std::ceil(r.w * scale_ / factor)));
    const int wh = std::max(1, static_cast<int>(std::ceil(r.h * scale_ / factor)));
    static const int hook = Device::get().addReleaseHook([] { g_blurs.clear(); });
    (void)hook;
    BlurEntry* hit = nullptr;
    for (auto& e : g_blurs)
        if (e.source.Get() == bmp && e.w == ww && e.h == wh && e.cover == cover && e.blur == blurDip &&
            e.saturation == saturation && e.factor == factor) {
            hit = &e;
            break;
        }
    if (!hit) {
        BlurEntry e;
        e.source = bmp;
        e.w = ww;
        e.h = wh;
        e.cover = cover;
        e.blur = blurDip;
        e.saturation = saturation;
        e.factor = factor;
        cairo_surface_t* out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ww, wh);
        cairo_t* wc = cairo_create(out);
        // The image scaled to cover r * scale, centered on r; in work pixels (1 / factor device pixels each).
        const double px = scale_ / factor;
        const double iw = sz.width * cover * px, ih = sz.height * cover * px;
        cairo_translate(wc, (r.w * px - iw) * 0.5, (r.h * px - ih) * 0.5);
        cairo_scale(wc, iw / sz.width, ih / sz.height);
        cairo_set_source_surface(wc, bmp->surface(), 0, 0);
        cairo_pattern_set_filter(cairo_get_source(wc), CAIRO_FILTER_GOOD);
        cairo_pattern_set_extend(cairo_get_source(wc), CAIRO_EXTEND_PAD);
        cairo_paint(wc);
        cairo_destroy(wc);
        cairo_surface_flush(out);
        uint8_t* data = cairo_image_surface_get_data(out);
        const int stride = cairo_image_surface_get_stride(out);
        saturateBGRA(data, ww, wh, stride, saturation);
        blurBGRA(data, ww, wh, stride, sigmaPx / factor);
        cairo_surface_mark_dirty(out);
        e.result = wrapImpl(out);   // holds the surface
        cairo_surface_destroy(out);
        g_blurs.insert(g_blurs.begin(), std::move(e));
        if (g_blurs.size() > 4) g_blurs.pop_back();
        hit = &g_blurs.front();
    }
    if (!hit->result) return;
    sk_->save();
    sk_->clipRect(toSk(r));
    // From r's origin, factor / scale DIPs a work pixel.
    sk_->drawImageRect(hit->result, SkRect::MakeXYWH(r.x, r.y, ww * factor / scale_, wh * factor / scale_),
                       SkSamplingOptions(SkFilterMode::kLinear));
    sk_->restore();
    applyMatrix();
}

// --- state -------------------------------------------------------------------------------------------

void Canvas::pushClip(const Rect& r) {
    sk_->save();
    sk_->clipRect(toSk(r), false);   // aliased: whole pixels, as Direct2D's axis-aligned clip
    saves_.push_back(0);
    clips_.push_back({clips_.back().r.intersect(r), true});
}

void Canvas::popClip() {
    if (clips_.size() <= 1 || !clips_.back().axisClip || saves_.empty() || saves_.back() != 0) return;
    sk_->restore();
    saves_.pop_back();
    clips_.pop_back();
    applyMatrix();
}

void Canvas::pushRoundedClip(const Rect& r, float radius) {
    sk_->save();
    sk_->clipRRect(rounded(r, radius), true);
    layers_.push_back({0, 1.f, {}, {}, 1.f, 1.f, current_});
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::popLayerNow() {
    const Layer l = layers_.back();
    layers_.pop_back();
    saves_.pop_back();
    --layerDepth_;
    switch (l.kind) {
        case 0:
        case 1:
            sk_->restore();
            break;
        default: {
            // The fade: the layer's pixels kept by the gradient's alpha (in the space it was pushed in).
            const Matrix keep = current_;
            current_ = l.at;
            applyMatrix();
            SkPaint p;
            p.setShader(linear(l.from, l.to, Color{0, 0, 0, std::clamp(l.opacityFrom, 0.f, 1.f)},
                               Color{0, 0, 0, std::clamp(l.opacityTo, 0.f, 1.f)}));
            p.setBlendMode(SkBlendMode::kDstIn);
            sk_->drawPaint(p);
            current_ = keep;
            sk_->restore();   // the layer
            sk_->restore();   // the bounds clip
            break;
        }
    }
    applyMatrix();
}

void Canvas::popLayer() {
    if (layerDepth_ <= 0 || layers_.empty() || saves_.empty() || saves_.back() != 1) return;
    if (!surfaceGroups_.empty() && surfaceGroups_.back() == layerDepth_) surfaceGroups_.pop_back();
    popLayerNow();
}

void Canvas::pushSurfaceGroup(float opacity) {
    pushOpacity(opacity);
    surfaceGroups_.push_back(layerDepth_);
}

void Canvas::pushOpacity(float opacity) {
    sk_->saveLayerAlphaf(nullptr, std::clamp(opacity, 0.f, 1.f));
    layers_.push_back({1, opacity, {}, {}, 1.f, 1.f, current_});
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::pushTransform(const Matrix& m) {
    transforms_.push_back(current_);
    current_ = m * current_;
    applyMatrix();
    // Map the visible rect into the new local space (inverse transform, axis-aligned bounds).
    Matrix inv = m;
    Rect vis = clips_.back().r;
    if (inv.Invert()) {
        const Point a = inv.TransformPoint({vis.x, vis.y});
        const Point b = inv.TransformPoint({vis.right(), vis.bottom()});
        vis = {std::min(a.x, b.x), std::min(a.y, b.y), std::abs(b.x - a.x), std::abs(b.y - a.y)};
    }
    clips_.push_back({vis, false});
}

void Canvas::popTransform() {
    if (transforms_.empty() || clips_.back().axisClip) return;
    current_ = transforms_.back();
    transforms_.pop_back();
    clips_.pop_back();
    applyMatrix();
}

void Canvas::pushScale(float s, Point c) { pushTransform(Matrix::Scale(s, s, c)); }

// ---- Offscreen ----------------------------------------------------------------------------------------------------
// On the CPU: a raster surface over a cairo image surface's pixels, which becomes the bitmap.

struct Offscreen::Impl {
    cairo_surface_t* surface = nullptr;
    sk_sp<SkSurface> target;
    std::unique_ptr<Canvas> canvas;
    BitmapPtr bitmap;
};

Offscreen::Offscreen(int widthPx, int heightPx, float scale)
    : impl_(std::make_unique<Impl>()), w_(std::max(0, widthPx)), h_(std::max(0, heightPx)), scale_(scale) {}

Offscreen::~Offscreen() {
    if (impl_->canvas) end();
    impl_->target.reset();
    if (impl_->surface) cairo_surface_destroy(impl_->surface);
}

Canvas* Offscreen::begin() {
    if (w_ <= 0 || h_ <= 0) return nullptr;
    if (impl_->canvas) end();
    // The previous picture is drawn again in place when nobody else holds its bitmap (Canvas_cairo.cpp).
    const bool reuse = impl_->surface && (!impl_->bitmap || impl_->bitmap->soleOwner());
    impl_->bitmap.Reset();
    if (!reuse) {
        impl_->target.reset();
        if (impl_->surface) cairo_surface_destroy(impl_->surface);
        impl_->surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w_, h_);   // cleared to transparent
        if (cairo_surface_status(impl_->surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(impl_->surface);
            impl_->surface = nullptr;
            return nullptr;
        }
        impl_->target = SkSurfaces::WrapPixels(SkImageInfo::Make(w_, h_, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
                                               cairo_image_surface_get_data(impl_->surface),
                                               static_cast<size_t>(cairo_image_surface_get_stride(impl_->surface)));
        if (!impl_->target) return nullptr;
    }
    cairo_surface_flush(impl_->surface);
    SkCanvas* sc = impl_->target->getCanvas();
    if (reuse) sc->clear(SK_ColorTRANSPARENT);   // cleared to transparent, as a new one
    impl_->canvas = std::make_unique<Canvas>(sc, scale_, Size{w_ / scale_, h_ / scale_});
    return impl_->canvas.get();
}

bool Offscreen::end() {
    if (!impl_->canvas) return false;
    impl_->canvas.reset();
    impl_->target->getCanvas()->restoreToCount(1);
    impl_->target->getCanvas()->resetMatrix();
    cairo_surface_mark_dirty(impl_->surface);
    impl_->bitmap = adopt(new Bitmap(cairo_surface_reference(impl_->surface)));
    return true;
}

BitmapPtr Offscreen::bitmap() const { return impl_->bitmap; }

bool Offscreen::pixels(Pixels& out) const {
    if (!impl_->surface || impl_->canvas) return false;
    cairo_surface_flush(impl_->surface);
    const uint8_t* data = cairo_image_surface_get_data(impl_->surface);
    const int stride = cairo_image_surface_get_stride(impl_->surface);
    out.width = w_;
    out.height = h_;
    out.stride = w_ * 4;
    out.bgra.resize(static_cast<size_t>(out.stride) * h_);
    for (int y = 0; y < h_; ++y)
        std::memcpy(out.bgra.data() + static_cast<size_t>(y) * out.stride, data + static_cast<size_t>(y) * stride,
                    static_cast<size_t>(out.stride));
    return true;
}

} // namespace st::gfx
