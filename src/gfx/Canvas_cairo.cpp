#include "gfx/Canvas.h"

// The Canvas over cairo (Linux). The cairo_t draws in device pixels; the canvas keeps its own transform (DIPs of the
// current local space -> the target's DIPs, as Direct2D's world transform) and sets cairo's matrix to it times the
// scale factor. Axis clips and layers map onto cairo's save stack (save / push_group) in the same LIFO order Direct2D
// requires; after every restore the canvas's own transform is applied again, so transforms may interleave with them as
// freely as on Windows. Effects Direct2D runs on the GPU (shadow, blur, saturation) are CPU box blurs of small cached
// masks here.

#include "gfx/Blur.h"
#include "gfx/Icons.h"
#include "gfx/Theme.h"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>
#include <numbers>
#include <string>
#include <unordered_map>

namespace st::gfx {

namespace {

constexpr double kPi = std::numbers::pi;

void roundedPath(cairo_t* cr, const Rect& r, float radius) {
    cairo_new_path(cr);
    const double rad = std::min({static_cast<double>(radius), r.w * 0.5, r.h * 0.5});
    if (rad <= 0.01) {
        cairo_rectangle(cr, r.x, r.y, r.w, r.h);
        return;
    }
    const double x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x1 - rad, y0 + rad, rad, -kPi / 2, 0);
    cairo_arc(cr, x1 - rad, y1 - rad, rad, 0, kPi / 2);
    cairo_arc(cr, x0 + rad, y1 - rad, rad, kPi / 2, kPi);
    cairo_arc(cr, x0 + rad, y0 + rad, rad, kPi, 3 * kPi / 2);
    cairo_close_path(cr);
}

void addStop(cairo_pattern_t* p, double offset, const Color& c) {
    cairo_pattern_add_color_stop_rgba(p, offset, c.r, c.g, c.b, c.a);
}

// ---- shadow masks -------------------------------------------------------------------------------------------------
// A blurred rounded rect as 8-bit alpha, per pixel size / radius / blur; drawn through cairo_mask with the color.
struct ShadowMask {
    cairo_surface_t* surface = nullptr;
    int pad = 0;   // pixels of blur around the rect
    size_t bytes = 0;
};
struct ShadowCache {
    std::unordered_map<std::string, std::pair<ShadowMask, std::list<std::string>::iterator>> map;
    std::list<std::string> lru;   // front = most recent
    size_t bytes = 0;
    static constexpr size_t kBudget = 16u << 20;

    void clear() {
        for (auto& [k, v] : map) cairo_surface_destroy(v.first.surface);
        map.clear();
        lru.clear();
        bytes = 0;
    }
    const ShadowMask* get(int w, int h, int radius, int blur) {
        const std::string key = std::to_string(w) + "x" + std::to_string(h) + "r" + std::to_string(radius) + "b" +
                                std::to_string(blur);
        if (auto it = map.find(key); it != map.end()) {
            lru.splice(lru.begin(), lru, it->second.second);
            return &it->second.first;
        }
        static const int hook = Device::get().addReleaseHook([this] { clear(); });
        (void)hook;
        ShadowMask m;
        m.pad = blur + 1;
        const int sw = w + 2 * m.pad, sh = h + 2 * m.pad;
        m.surface = cairo_image_surface_create(CAIRO_FORMAT_A8, sw, sh);
        if (cairo_surface_status(m.surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(m.surface);
            return nullptr;
        }
        cairo_t* cr = cairo_create(m.surface);
        roundedPath(cr, {static_cast<float>(m.pad), static_cast<float>(m.pad), static_cast<float>(w), static_cast<float>(h)},
                    static_cast<float>(radius));
        cairo_set_source_rgba(cr, 0, 0, 0, 1);
        cairo_fill(cr);
        cairo_destroy(cr);
        cairo_surface_flush(m.surface);
        blurA8(cairo_image_surface_get_data(m.surface), sw, sh, cairo_image_surface_get_stride(m.surface), blur / 3.f);
        cairo_surface_mark_dirty(m.surface);
        m.bytes = static_cast<size_t>(cairo_image_surface_get_stride(m.surface)) * sh;
        bytes += m.bytes;
        lru.push_front(key);
        auto& slot = map[key];
        slot = {m, lru.begin()};
        while (bytes > kBudget && lru.size() > 1) {
            auto victim = map.find(lru.back());
            bytes -= victim->second.first.bytes;
            cairo_surface_destroy(victim->second.first.surface);
            map.erase(victim);
            lru.pop_back();
        }
        return &map.find(key)->second.first;
    }
};
ShadowCache g_shadows;

// ---- blurred images -----------------------------------------------------------------------------------------------
// blurredImage(): computed at a reduced size (the blur hides it) and kept for the next frames while nothing changes.
struct BlurEntry {
    BitmapPtr source;    // held: its address stays unique while cached
    int w = 0, h = 0;    // work size
    float cover = 0, blur = 0, saturation = 0, factor = 1;
    cairo_surface_t* result = nullptr;
};
std::vector<BlurEntry> g_blurs;   // a few, most recent first

void clearBlurs() {
    for (auto& e : g_blurs) cairo_surface_destroy(e.result);
    g_blurs.clear();
}

cairo_filter_t filterOf(Interp i) {
    switch (i) {
        case Interp::Nearest: return CAIRO_FILTER_NEAREST;
        case Interp::Linear: return CAIRO_FILTER_BILINEAR;
        case Interp::Cubic: return CAIRO_FILTER_GOOD;
        case Interp::HighQuality: return CAIRO_FILTER_GOOD;
    }
    return CAIRO_FILTER_GOOD;
}

} // namespace

Canvas::Canvas(cairo_t* cr, float scale, Size size) : cr_(cr), size_(size), scale_(scale) {
    clips_.push_back({{0, 0, size.w, size.h}, false});
    cairo_set_antialias(cr_, CAIRO_ANTIALIAS_DEFAULT);
    applyMatrix();
}

Canvas::~Canvas() {
    while (!saves_.empty()) {
        if (saves_.back() == 0) {
            cairo_restore(cr_);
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
    cairo_matrix_t m;
    const Matrix& t = current_;
    const float det = t._11 * t._22 - t._12 * t._21;
    if (!(std::abs(det) > 1e-12f) || !std::isfinite(det) || !std::isfinite(t._31) || !std::isfinite(t._32)) {
        // A singular transform (a scale animated through 0) draws nothing on Windows; cairo would refuse it and stop
        // drawing for the frame. A vanishing one draws (almost) nothing.
        cairo_matrix_init(&m, 1e-4, 0, 0, 1e-4, std::isfinite(t._31) ? t._31 * scale_ : 0,
                          std::isfinite(t._32) ? t._32 * scale_ : 0);
    } else {
        cairo_matrix_init(&m, t._11 * scale_, t._12 * scale_, t._21 * scale_, t._22 * scale_, t._31 * scale_,
                          t._32 * scale_);
    }
    cairo_set_matrix(cr_, &m);
}

void Canvas::setSource(const Color& c) { cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a); }

void Canvas::clear(const Color& c) {
    cairo_save(cr_);
    cairo_set_operator(cr_, CAIRO_OPERATOR_SOURCE);
    setSource(c);
    cairo_paint(cr_);
    cairo_restore(cr_);
}

Color Canvas::surface() const { return translucent_ ? colors().bgBackdrop : colors().bgBase; }

void Canvas::fillSurface(const Rect& r, float opacity) {
    if (!surfaceGroups_.empty()) {   // the surface is below the group: make these pixels transparent (by `opacity`)
        if (r.empty() || opacity <= 0.001f) return;
        pushClip(r);
        cairo_save(cr_);
        if (opacity >= 0.999f) {
            cairo_set_operator(cr_, CAIRO_OPERATOR_CLEAR);
            cairo_paint(cr_);
        } else {
            cairo_set_operator(cr_, CAIRO_OPERATOR_DEST_OUT);
            cairo_set_source_rgba(cr_, 0, 0, 0, opacity);
            cairo_paint(cr_);
        }
        cairo_restore(cr_);
        popClip();
        return;
    }
    if (!translucent_) return fillRect(r, colors().bgBase.mulAlpha(opacity));
    if (r.empty() || opacity <= 0.001f) return;
    const Color s = colors().bgBackdrop;
    pushClip(r);
    cairo_save(cr_);
    if (opacity >= 0.999f) {
        cairo_set_operator(cr_, CAIRO_OPERATOR_SOURCE);
        setSource(s);
        cairo_paint(cr_);
    } else {   // (1 - t) * dst + t * surface
        cairo_set_operator(cr_, CAIRO_OPERATOR_DEST_OUT);
        cairo_set_source_rgba(cr_, 0, 0, 0, opacity);
        cairo_paint(cr_);
        cairo_set_operator(cr_, CAIRO_OPERATOR_ADD);
        setSource(s.mulAlpha(opacity));
        cairo_paint(cr_);
    }
    cairo_restore(cr_);
    popClip();
}

void Canvas::pushFade(const Rect& bounds, Point from, Point to, float opacityFrom, float opacityTo) {
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, bounds.x, bounds.y, bounds.w, bounds.h);
    cairo_clip(cr_);
    cairo_push_group(cr_);
    layers_.push_back({2, 1.f, from, to, opacityFrom, opacityTo, current_});
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::fillRect(const Rect& r, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    setSource(c);
    cairo_fill(cr_);
}

void Canvas::fillRounded(const Rect& r, float radius, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    if (radius <= 0.01f) return fillRect(r, c);
    roundedPath(cr_, r, radius);
    setSource(c);
    cairo_fill(cr_);
}

void Canvas::fillCircle(Point p, float radius, const Color& c) {
    if (c.a <= 0.001f || radius <= 0) return;
    cairo_new_path(cr_);
    cairo_arc(cr_, p.x, p.y, radius, 0, 2 * kPi);
    setSource(c);
    cairo_fill(cr_);
}

void Canvas::strokeRounded(const Rect& r, float radius, const Color& c, float width) {
    if (c.a <= 0.001f || r.empty()) return;
    // Stroke centered on a half-pixel inset so 1px borders stay crisp.
    const float inset = width * 0.5f;
    roundedPath(cr_, r.inset(inset), std::max(0.f, radius - inset));
    setSource(c);
    cairo_set_line_width(cr_, width);
    cairo_stroke(cr_);
}

void Canvas::strokeCircle(Point p, float radius, const Color& c, float width) {
    if (c.a <= 0.001f) return;
    cairo_new_path(cr_);
    cairo_arc(cr_, p.x, p.y, std::max(0.f, radius - width * 0.5f), 0, 2 * kPi);
    setSource(c);
    cairo_set_line_width(cr_, width);
    cairo_stroke(cr_);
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
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_move_to(cr_, a.x, a.y);
    cairo_line_to(cr_, b.x, b.y);
    cairo_set_line_cap(cr_, roundCaps ? CAIRO_LINE_CAP_ROUND : CAIRO_LINE_CAP_BUTT);
    cairo_set_line_join(cr_, roundCaps ? CAIRO_LINE_JOIN_ROUND : CAIRO_LINE_JOIN_MITER);
    cairo_set_line_width(cr_, width);
    setSource(c);
    cairo_stroke(cr_);
    cairo_restore(cr_);
}

void Canvas::arc(Point center, float radius, float startDeg, float sweepDeg, const Color& c, float width) {
    if (std::abs(sweepDeg) < 0.1f || c.a <= 0.001f) return;
    const double a0 = (startDeg - 90.0) * kPi / 180.0, a1 = (startDeg + sweepDeg - 90.0) * kPi / 180.0;
    cairo_save(cr_);
    cairo_new_path(cr_);
    if (sweepDeg > 0) cairo_arc(cr_, center.x, center.y, radius, a0, a1);
    else cairo_arc_negative(cr_, center.x, center.y, radius, a0, a1);
    cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr_, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr_, width);
    setSource(c);
    cairo_stroke(cr_);
    cairo_restore(cr_);
}

void Canvas::polyline(const Point* pts, size_t count, const Color& c, float width, bool closed) {
    if (count < 2 || c.a <= 0.001f || width <= 0) return;
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_move_to(cr_, pts[0].x, pts[0].y);
    for (size_t i = 1; i < count; ++i) cairo_line_to(cr_, pts[i].x, pts[i].y);
    if (closed) cairo_close_path(cr_);
    cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr_, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr_, width);
    setSource(c);
    cairo_stroke(cr_);
    cairo_restore(cr_);
}

namespace {
// The Path's rings as cairo's current path at offset + p * scale (the path keeps device coordinates, so the scale is
// gone again when it is filled or stroked).
void pathRings(cairo_t* cr, const Path& path, Point offset, float scale) {
    cairo_new_path(cr);
    cairo_save(cr);
    cairo_translate(cr, offset.x, offset.y);
    cairo_scale(cr, scale, scale);
    for (const auto& ring : path.rings()) {
        if (ring.size() < 2) continue;
        cairo_move_to(cr, ring[0].x, ring[0].y);
        for (size_t i = 1; i < ring.size(); ++i) cairo_line_to(cr, ring[i].x, ring[i].y);
        cairo_close_path(cr);
    }
    cairo_restore(cr);
}
} // namespace

void Canvas::fillPath(const Path& path, Point offset, float scale, const Color& c) {
    if (c.a <= 0.001f || !(scale > 0) || path.empty()) return;
    cairo_save(cr_);
    pathRings(cr_, path, offset, scale);
    cairo_set_fill_rule(cr_, CAIRO_FILL_RULE_EVEN_ODD);
    setSource(c);
    cairo_fill(cr_);
    cairo_restore(cr_);
}

void Canvas::strokePath(const Path& path, Point offset, float scale, const Color& c, float width) {
    if (c.a <= 0.001f || !(scale > 0) || width <= 0 || path.empty()) return;
    cairo_save(cr_);
    pathRings(cr_, path, offset, scale);
    cairo_set_line_join(cr_, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr_, width);
    setSource(c);
    cairo_stroke(cr_);
    cairo_restore(cr_);
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const Color& a, const Color& b) {
    if (r.empty()) return;
    cairo_pattern_t* p = cairo_pattern_create_linear(from.x, from.y, to.x, to.y);
    addStop(p, 0, a);
    addStop(p, 1, b);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    cairo_set_source(cr_, p);
    cairo_fill(cr_);
    cairo_pattern_destroy(p);
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, std::initializer_list<std::pair<float, Color>> stops) {
    fillLinearGradient(r, from, to, stops.begin(), stops.size());
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const std::pair<float, Color>* stops, size_t count) {
    if (r.empty() || !stops || count == 0) return;
    cairo_pattern_t* p = cairo_pattern_create_linear(from.x, from.y, to.x, to.y);
    for (size_t i = 0; i < std::min<size_t>(count, 32); ++i) addStop(p, stops[i].first, stops[i].second);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    cairo_set_source(cr_, p);
    cairo_fill(cr_);
    cairo_pattern_destroy(p);
}

void Canvas::fillRadialGradient(const Rect& r, Point c, float radius, const Color& inner, const Color& outer) {
    if (r.empty() || radius <= 0) return;
    cairo_pattern_t* p = cairo_pattern_create_radial(c.x, c.y, 0, c.x, c.y, radius);
    addStop(p, 0, inner);
    addStop(p, 1, outer);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    cairo_set_source(cr_, p);
    cairo_fill(cr_);
    cairo_pattern_destroy(p);
}

// --- text ----------------------------------------------------------------------------------------

void Canvas::drawLayout(TextLayout* layout, float x, float y, bool snapLines) {
    const float lh = layout->lineHeight(), base = layout->baseline();
    const auto& lines = layout->lines();
    // Direct2D puts each line's baseline on a whole device pixel (DrawTextLayout without NO_SNAP); the snapped path
    // does the same here, else a paragraph whose line height isn't whole pixels gets every other line blurred
    // vertically. Only under an axis-aligned transform (a rotated one has no pixel rows to snap to).
    cairo_matrix_t m;
    cairo_get_matrix(cr_, &m);
    const bool snap = snapLines && m.xy == 0 && m.yx == 0 && m.yy > 0;
    // Lines outside the visible area are skipped (long lyrics, wrapped descriptions).
    const Rect& vis = clips_.back().r;
    for (size_t i = 0; i < lines.size(); ++i) {
        const float top = y + lh * static_cast<float>(i);
        if (top > vis.bottom() + lh * 2 || top + lh * 2 < vis.y) continue;
        double bx = x + lines[i].x, by = top + base;
        if (snap) {
            cairo_user_to_device(cr_, &bx, &by);
            by = std::round(by);
            cairo_device_to_user(cr_, &bx, &by);
        }
        cairo_move_to(cr_, bx, by);
        pango_cairo_show_layout_line(cr_, static_cast<PangoLayoutLine*>(lines[i].line));
    }
    cairo_new_path(cr_);
}

void Canvas::text(TextLayout* layout, float x, float y, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    // Snap the origin to whole pixels: sharper glyphs and no shimmer while scrolling.
    x = std::round(x * scale_) / scale_;
    y = std::round(y * scale_) / scale_;
    setSource(c);
    drawLayout(layout, x, y, true);
}

void Canvas::textUnsnapped(TextLayout* layout, Point origin, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    setSource(c);
    drawLayout(layout, origin.x, origin.y);
}

void Canvas::textGradient(TextLayout* layout, Point origin, float x0, float x1, const Color& a, const Color& b) {
    if (!layout) return;
    cairo_pattern_t* p = cairo_pattern_create_linear(origin.x + x0, 0, origin.x + x1, 0);
    addStop(p, 0, a);
    addStop(p, 1, b);
    cairo_set_source(cr_, p);
    drawLayout(layout, origin.x, origin.y);
    cairo_pattern_destroy(p);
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

void Canvas::icon(std::string_view name, const Rect& r, const Color& c) { Icons::draw(cr_, name, r, c, scale_); }

void Canvas::iconColored(std::string_view name, const Rect& r, float opacity) {
    Icons::drawColored(cr_, name, r, scale_, opacity);
}

void Canvas::iconRecolored(std::string_view name, const Rect& r, const Color& key, const Color& color) {
    Icons::drawRecolored(cr_, name, r, scale_, key, color);
}

void Canvas::image(Bitmap* bmp, const Rect& r, float radius, float opacity) {
    if (!bmp || r.empty() || opacity <= 0.001f) return;
    const auto sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;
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
    cairo_pattern_t* p = cairo_pattern_create_for_surface(bmp->surface());
    cairo_matrix_t m;   // user space -> bitmap pixels
    cairo_matrix_init_translate(&m, src.x, src.y);
    cairo_matrix_scale(&m, src.w / r.w, src.h / r.h);
    cairo_matrix_translate(&m, -r.x, -r.y);
    cairo_pattern_set_matrix(p, &m);
    cairo_pattern_set_filter(p, CAIRO_FILTER_GOOD);
    cairo_pattern_set_extend(p, CAIRO_EXTEND_PAD);
    roundedPath(cr_, r, radius > 0.5f ? radius : 0.f);
    cairo_set_source(cr_, p);
    if (opacity >= 0.999f) {
        cairo_fill(cr_);
    } else {
        cairo_save(cr_);
        cairo_clip(cr_);
        cairo_paint_with_alpha(cr_, opacity);
        cairo_restore(cr_);
    }
    cairo_pattern_destroy(p);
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
    cairo_pattern_t* p = cairo_pattern_create_for_surface(bmp->surface());
    cairo_matrix_t m;
    cairo_matrix_init_translate(&m, s.x, s.y);
    cairo_matrix_scale(&m, s.w / dst.w, s.h / dst.h);
    cairo_matrix_translate(&m, -dst.x, -dst.y);
    cairo_pattern_set_matrix(p, &m);
    cairo_pattern_set_filter(p, filterOf(interp));
    cairo_pattern_set_extend(p, CAIRO_EXTEND_PAD);
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, dst.x, dst.y, dst.w, dst.h);
    cairo_clip(cr_);
    cairo_set_source(cr_, p);
    cairo_paint_with_alpha(cr_, opacity);
    cairo_restore(cr_);
    cairo_pattern_destroy(p);
}

void Canvas::fillTiled(const Rect& r, Bitmap* tile, float opacity) {
    if (!tile || r.empty() || opacity <= 0.001f) return;
    cairo_pattern_t* p = cairo_pattern_create_for_surface(tile->surface());
    cairo_matrix_t m;   // one texel per device pixel
    cairo_matrix_init_scale(&m, scale_, scale_);
    cairo_pattern_set_matrix(p, &m);
    cairo_pattern_set_filter(p, CAIRO_FILTER_NEAREST);
    cairo_pattern_set_extend(p, CAIRO_EXTEND_REPEAT);
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    cairo_clip(cr_);
    cairo_set_source(cr_, p);
    cairo_paint_with_alpha(cr_, opacity);
    cairo_restore(cr_);
    cairo_pattern_destroy(p);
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
    cairo_pattern_t* p = cairo_pattern_create_linear(cx - half, 0, cx + half, 0);
    addStop(p, 0, c.skeletonBase.withAlpha(0));
    addStop(p, 0.5, c.skeletonShine.mulAlpha(0.6f));
    addStop(p, 1, c.skeletonBase.withAlpha(0));
    roundedPath(cr_, r, radius);
    cairo_set_source(cr_, p);
    cairo_fill(cr_);
    cairo_pattern_destroy(p);
}

// --- effects ---------------------------------------------------------------------------------------

void Canvas::shadow(const Rect& r, float radius, float blur, float offsetY, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    const int w = std::max(1, static_cast<int>(std::lround(r.w * scale_)));
    const int h = std::max(1, static_cast<int>(std::lround(r.h * scale_)));
    const int rad = static_cast<int>(std::lround(radius * scale_));
    const int bl = std::max(0, static_cast<int>(std::lround(blur * scale_)));
    const ShadowMask* mask = g_shadows.get(w, h, rad, bl);
    if (!mask) return;
    cairo_save(cr_);
    cairo_translate(cr_, r.x, r.y + offsetY);
    cairo_scale(cr_, 1.0 / scale_, 1.0 / scale_);
    // On whole device pixels: a mask at a fractional offset is sampled bilinearly (pixman's slow path, most of a
    // phone's frame for the mini player's glow); a blur moved by under a pixel looks the same.
    cairo_matrix_t m;
    cairo_get_matrix(cr_, &m);
    if (m.xy == 0 && m.yx == 0) {
        m.x0 = std::round(m.x0);
        m.y0 = std::round(m.y0);
        cairo_set_matrix(cr_, &m);
    }
    setSource(c);
    cairo_mask_surface(cr_, mask->surface, -mask->pad, -mask->pad);
    cairo_restore(cr_);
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
    static const int hook = Device::get().addReleaseHook([] { clearBlurs(); });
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
        e.result = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ww, wh);
        cairo_t* wc = cairo_create(e.result);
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
        cairo_surface_flush(e.result);
        uint8_t* data = cairo_image_surface_get_data(e.result);
        const int stride = cairo_image_surface_get_stride(e.result);
        saturateBGRA(data, ww, wh, stride, saturation);
        blurBGRA(data, ww, wh, stride, sigmaPx / factor);
        cairo_surface_mark_dirty(e.result);
        g_blurs.insert(g_blurs.begin(), std::move(e));
        while (g_blurs.size() > 4) {
            cairo_surface_destroy(g_blurs.back().result);
            g_blurs.pop_back();
        }
        hit = &g_blurs.front();
    }
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    cairo_clip(cr_);
    cairo_translate(cr_, r.x, r.y);
    cairo_scale(cr_, factor / scale_, factor / scale_);
    cairo_set_source_surface(cr_, hit->result, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr_), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr_), CAIRO_EXTEND_PAD);
    cairo_paint(cr_);
    cairo_restore(cr_);
}

// --- state -------------------------------------------------------------------------------------------

void Canvas::pushClip(const Rect& r) {
    cairo_save(cr_);
    cairo_new_path(cr_);
    cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
    cairo_set_antialias(cr_, CAIRO_ANTIALIAS_NONE);   // aliased: whole pixels, as Direct2D's axis-aligned clip
    cairo_clip(cr_);
    cairo_set_antialias(cr_, CAIRO_ANTIALIAS_DEFAULT);
    saves_.push_back(0);
    clips_.push_back({clips_.back().r.intersect(r), true});
}

void Canvas::popClip() {
    if (clips_.size() <= 1 || !clips_.back().axisClip || saves_.empty() || saves_.back() != 0) return;
    cairo_restore(cr_);
    saves_.pop_back();
    clips_.pop_back();
    applyMatrix();
}

void Canvas::pushRoundedClip(const Rect& r, float radius) {
    cairo_save(cr_);
    roundedPath(cr_, r, radius);
    cairo_clip(cr_);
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
            cairo_restore(cr_);
            break;
        case 1:
            cairo_pop_group_to_source(cr_);
            cairo_paint_with_alpha(cr_, std::clamp(l.opacity, 0.f, 1.f));
            break;
        default: {
            cairo_pop_group_to_source(cr_);   // the source is fixed in the user space it was set in
            const Matrix keep = current_;
            current_ = l.at;
            applyMatrix();
            cairo_pattern_t* mask = cairo_pattern_create_linear(l.from.x, l.from.y, l.to.x, l.to.y);
            cairo_pattern_add_color_stop_rgba(mask, 0, 0, 0, 0, std::clamp(l.opacityFrom, 0.f, 1.f));
            cairo_pattern_add_color_stop_rgba(mask, 1, 0, 0, 0, std::clamp(l.opacityTo, 0.f, 1.f));
            cairo_mask(cr_, mask);
            cairo_pattern_destroy(mask);
            current_ = keep;
            cairo_restore(cr_);   // the bounds clip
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
    cairo_push_group(cr_);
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

struct Offscreen::Impl {
    cairo_surface_t* surface = nullptr;
    cairo_t* cr = nullptr;
    std::unique_ptr<Canvas> canvas;
    BitmapPtr bitmap;
};

Offscreen::Offscreen(int widthPx, int heightPx, float scale)
    : impl_(std::make_unique<Impl>()), w_(std::max(0, widthPx)), h_(std::max(0, heightPx)), scale_(scale) {}

Offscreen::~Offscreen() {
    if (impl_->canvas) end();
    if (impl_->surface) cairo_surface_destroy(impl_->surface);
}

Canvas* Offscreen::begin() {
    if (w_ <= 0 || h_ <= 0) return nullptr;
    if (impl_->canvas) end();
    // The previous picture is drawn again in place when nobody else holds its bitmap (a layer kept for repeated
    // redraws, CoverBackdrop's plate): a new surface would be new pages for the kernel to zero, megabytes a frame.
    const bool reuse = impl_->surface && (!impl_->bitmap || impl_->bitmap->soleOwner());
    impl_->bitmap.Reset();
    if (!reuse) {
        if (impl_->surface) cairo_surface_destroy(impl_->surface);
        impl_->surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w_, h_);   // cleared to transparent
        if (cairo_surface_status(impl_->surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(impl_->surface);
            impl_->surface = nullptr;
            return nullptr;
        }
    }
    impl_->cr = cairo_create(impl_->surface);
    if (reuse) {   // cleared to transparent, as a new one
        cairo_set_operator(impl_->cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(impl_->cr);
        cairo_set_operator(impl_->cr, CAIRO_OPERATOR_OVER);
    }
    impl_->canvas = std::make_unique<Canvas>(impl_->cr, scale_, Size{w_ / scale_, h_ / scale_});
    return impl_->canvas.get();
}

bool Offscreen::end() {
    if (!impl_->canvas) return false;
    impl_->canvas.reset();
    const bool ok = cairo_status(impl_->cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(impl_->cr);
    impl_->cr = nullptr;
    cairo_surface_flush(impl_->surface);
    if (!ok) return false;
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
