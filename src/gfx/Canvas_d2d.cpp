#include "gfx/Canvas.h"

#include "gfx/Icons.h"
#include "gfx/Theme.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace st::gfx {

namespace {

// Device-dependent objects shared by all canvases; rebuilt after device loss or an idle release.
struct Shared {
    uint64_t generation = 0;
    ComPtr<ID2D1BitmapBrush1> bitmapBrush, tileBrush;
    ComPtr<ID2D1Effect> shadow, blur, saturation, scale, flood;
    ComPtr<ID2D1StrokeStyle1> roundCaps;
    // Multi-stop gradients drawn frame after frame with the same stops (the edge light's beam, whose stops change only
    // while it fades or the accent cross-fades): their stop collections (a texture each) are kept, the last 8 made.
    struct Stops {
        std::vector<D2D1_GRADIENT_STOP> stops;
        ComPtr<ID2D1GradientStopCollection> collection;
    };
    Stops gradients[8];
    size_t nextGradient = 0;

    void resetGradients() {
        for (Stops& g : gradients) {
            g.stops.clear();
            g.collection.Reset();
        }
    }

    ID2D1GradientStopCollection* gradient(ID2D1DeviceContext5* dc, const D2D1_GRADIENT_STOP* s, UINT n) {
        for (Stops& g : gradients)
            if (g.collection && g.stops.size() == n && std::memcmp(g.stops.data(), s, n * sizeof(*s)) == 0)
                return g.collection.Get();
        Stops& g = gradients[nextGradient++ % std::size(gradients)];
        g.collection.Reset();
        g.stops.clear();
        if (FAILED(dc->CreateGradientStopCollection(s, n, &g.collection))) return nullptr;
        g.stops.assign(s, s + n);
        return g.collection.Get();
    }

    void reset() {
        generation = 0;
        bitmapBrush.Reset();
        tileBrush.Reset();
        shadow.Reset();
        blur.Reset();
        saturation.Reset();
        scale.Reset();
        flood.Reset();
        roundCaps.Reset();
        resetGradients();
    }

    void ensure(ID2D1DeviceContext5* dc) {
        const uint64_t gen = Device::get().generation();
        if (gen == generation) return;
        static const int hook = Device::get().addReleaseHook([this] { reset(); });
        (void)hook;
        generation = gen;
        resetGradients();
        bitmapBrush.Reset();
        dc->CreateBitmapBrush(nullptr, D2D1::BitmapBrushProperties1(), D2D1::BrushProperties(), &bitmapBrush);
        tileBrush.Reset();
        dc->CreateBitmapBrush(nullptr,
                              D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                                           D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
                              D2D1::BrushProperties(), &tileBrush);
        dc->CreateEffect(CLSID_D2D1Shadow, shadow.ReleaseAndGetAddressOf());
        dc->CreateEffect(CLSID_D2D1GaussianBlur, blur.ReleaseAndGetAddressOf());
        dc->CreateEffect(CLSID_D2D1Saturation, saturation.ReleaseAndGetAddressOf());
        dc->CreateEffect(CLSID_D2D1Scale, scale.ReleaseAndGetAddressOf());
        dc->CreateEffect(CLSID_D2D1Flood, flood.ReleaseAndGetAddressOf());
        const D2D1_STROKE_STYLE_PROPERTIES1 props{D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                  D2D1_LINE_JOIN_ROUND, 10.f, D2D1_DASH_STYLE_SOLID, 0.f,
                                                  D2D1_STROKE_TRANSFORM_TYPE_NORMAL};
        Device::get().d2dFactory()->CreateStrokeStyle(props, nullptr, 0, roundCaps.ReleaseAndGetAddressOf());
    }
};
Shared g_shared;

} // namespace

Canvas::Canvas(ID2D1DeviceContext5* dc, float scale) : dc_(dc), scale_(scale) {
    g_shared.ensure(dc);
    dc_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush_);
    D2D1_SIZE_F size = dc_->GetSize();
    clips_.push_back({{0, 0, size.width, size.height}, false});
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}

Canvas::~Canvas() {
    while (clips_.size() > 1) {
        if (clips_.back().axisClip) popClip();
        else popTransform();
    }
}

Size Canvas::targetSize() const {
    const D2D1_SIZE_F s = dc_->GetSize();
    return {s.width, s.height};
}

Matrix Canvas::transform() const {
    D2D1_MATRIX_3X2_F m;
    dc_->GetTransform(&m);
    return *D2D1::Matrix3x2F::ReinterpretBaseType(&m);
}

ID2D1SolidColorBrush* Canvas::brush(const Color& c) {
    brush_->SetColor(c.d2d());
    return brush_.Get();
}

void Canvas::clear(const Color& c) { dc_->Clear(c.d2d()); }

Color Canvas::surface() const { return translucent_ ? colors().bgBackdrop : colors().bgBase; }

void Canvas::fillSurface(const Rect& r, float opacity) {
    if (!surfaceGroups_.empty()) {   // the surface is below the group: make these pixels transparent (by `opacity`)
        if (r.empty() || opacity <= 0.001f) return;
        pushClip(r);
        if (opacity >= 0.999f) {
            dc_->Clear(D2D1::ColorF(0, 0, 0, 0));
        } else if (auto* flood = g_shared.flood.Get()) {
            const D2D1_RECT_F area = r.inset(-2).d2d();
            flood->SetValue(D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(0, 0, 0, opacity));
            dc_->DrawImage(flood, nullptr, &area, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_DESTINATION_OUT);
        }
        popClip();
        return;
    }
    if (!translucent_) return fillRect(r, colors().bgBase.mulAlpha(opacity));
    if (r.empty() || opacity <= 0.001f) return;
    const Color s = colors().bgBackdrop;
    pushClip(r);   // aliased: whole pixels, no seam along the edges
    if (opacity >= 0.999f) {
        dc_->Clear(s.d2d());   // limited to the clip: the pixels become exactly the surface
    } else if (auto* flood = g_shared.flood.Get()) {
        // (1 - t) * dst + t * surface: destination-out by t, then add t times the surface's premultiplied color.
        const D2D1_RECT_F area = r.inset(-2).d2d();
        flood->SetValue(D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(0, 0, 0, opacity));
        dc_->DrawImage(flood, nullptr, &area, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_DESTINATION_OUT);
        dc_->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_ADD);
        dc_->FillRectangle(area, brush(s.mulAlpha(opacity)));
        dc_->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    }
    popClip();
}

void Canvas::pushFade(const Rect& bounds, Point from, Point to, float opacityFrom, float opacityTo) {
    const D2D1_GRADIENT_STOP stops[] = {{0.f, D2D1::ColorF(0, 0, 0, opacityFrom)}, {1.f, D2D1::ColorF(0, 0, 0, opacityTo)}};
    ComPtr<ID2D1GradientStopCollection> coll;
    dc_->CreateGradientStopCollection(stops, 2, &coll);
    ComPtr<ID2D1LinearGradientBrush> mask;
    dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({from.x, from.y}, {to.x, to.y}), coll.Get(), &mask);
    // The layer keeps its own reference to the opacity brush until PopLayer.
    dc_->PushLayer(D2D1::LayerParameters1(bounds.d2d(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
                                          1.f, mask.Get()),
                   nullptr);
    ++layerDepth_;
}

void Canvas::fillRect(const Rect& r, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    dc_->FillRectangle(r.d2d(), brush(c));
}

void Canvas::fillRounded(const Rect& r, float radius, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    if (radius <= 0.01f) return fillRect(r, c);
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), brush(c));
}

void Canvas::fillCircle(Point p, float radius, const Color& c) {
    if (c.a <= 0.001f || radius <= 0) return;
    dc_->FillEllipse(D2D1::Ellipse({p.x, p.y}, radius, radius), brush(c));
}

void Canvas::strokeRounded(const Rect& r, float radius, const Color& c, float width) {
    if (c.a <= 0.001f || r.empty()) return;
    // Stroke centered on a half-pixel inset so 1px borders stay crisp.
    const float inset = width * 0.5f;
    const Rect s = r.inset(inset);
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(s.d2d(), std::max(0.f, radius - inset), std::max(0.f, radius - inset)),
                              brush(c), width);
}

void Canvas::strokeCircle(Point p, float radius, const Color& c, float width) {
    if (c.a <= 0.001f) return;
    dc_->DrawEllipse(D2D1::Ellipse({p.x, p.y}, radius - width * 0.5f, radius - width * 0.5f), brush(c), width);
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
    dc_->DrawLine({a.x, a.y}, {b.x, b.y}, brush(c), width, roundCaps ? g_shared.roundCaps.Get() : nullptr);
}

void Canvas::arc(Point center, float radius, float startDeg, float sweepDeg, const Color& c, float width) {
    if (std::abs(sweepDeg) < 0.1f) return;
    ComPtr<ID2D1PathGeometry> geo;
    Device::get().d2dFactory()->CreatePathGeometry(&geo);
    ComPtr<ID2D1GeometrySink> sink;
    geo->Open(&sink);
    auto pt = [&](float deg) {
        const float rad = (deg - 90.f) * std::numbers::pi_v<float> / 180.f;
        return D2D1::Point2F(center.x + radius * std::cos(rad), center.y + radius * std::sin(rad));
    };
    sink->BeginFigure(pt(startDeg), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(pt(startDeg + sweepDeg), D2D1::SizeF(radius, radius), 0,
                                  sweepDeg > 0 ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                  std::abs(sweepDeg) > 180 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    dc_->DrawGeometry(geo.Get(), brush(c), width, g_shared.roundCaps.Get());
}

void Canvas::polyline(const Point* pts, size_t count, const Color& c, float width, bool closed) {
    if (count < 2 || c.a <= 0.001f || width <= 0) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(Device::get().d2dFactory()->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return;
    sink->BeginFigure({pts[0].x, pts[0].y}, D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t i = 1; i < count; ++i) sink->AddLine({pts[i].x, pts[i].y});
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) return;
    dc_->DrawGeometry(geo.Get(), brush(c), width, g_shared.roundCaps.Get());
}

namespace {
// The Path's geometry (made once, on the shared factory): every ring a closed figure, filled by the even-odd rule.
ID2D1PathGeometry* pathGeometry(ComPtr<ID2D1PathGeometry>& cached, bool& failed, const std::vector<std::vector<Point>>& rings) {
    if (cached) return cached.Get();
    if (failed || rings.empty()) return nullptr;
    failed = true;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(Device::get().d2dFactory()->CreatePathGeometry(&geo))) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return nullptr;
    sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
    for (const auto& ring : rings) {
        if (ring.size() < 2) continue;
        sink->BeginFigure({ring[0].x, ring[0].y}, D2D1_FIGURE_BEGIN_FILLED);
        for (size_t i = 1; i < ring.size(); ++i) sink->AddLine({ring[i].x, ring[i].y});
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    }
    if (FAILED(sink->Close())) return nullptr;
    failed = false;
    cached = std::move(geo);
    return cached.Get();
}
} // namespace

void Canvas::fillPath(const Path& path, Point offset, float scale, const Color& c) {
    if (c.a <= 0.001f || !(scale > 0)) return;
    ID2D1PathGeometry* geo = pathGeometry(path.geometry_, path.failed_, path.rings_);
    if (!geo) return;
    D2D1_MATRIX_3X2_F old;
    dc_->GetTransform(&old);
    dc_->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(offset.x, offset.y) *
                      *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
    dc_->FillGeometry(geo, brush(c));
    dc_->SetTransform(old);
}

void Canvas::strokePath(const Path& path, Point offset, float scale, const Color& c, float width) {
    if (c.a <= 0.001f || !(scale > 0) || width <= 0) return;
    ID2D1PathGeometry* geo = pathGeometry(path.geometry_, path.failed_, path.rings_);
    if (!geo) return;
    D2D1_MATRIX_3X2_F old;
    dc_->GetTransform(&old);
    dc_->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(offset.x, offset.y) *
                      *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
    // The pen is scaled with the geometry: divided back to `width` DIPs.
    dc_->DrawGeometry(geo, brush(c), width / scale, g_shared.roundCaps.Get());
    dc_->SetTransform(old);
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const Color& a, const Color& b) {
    if (r.empty()) return;
    const D2D1_GRADIENT_STOP stops[] = {{0.f, a.d2d()}, {1.f, b.d2d()}};
    ComPtr<ID2D1GradientStopCollection> coll;
    dc_->CreateGradientStopCollection(stops, 2, &coll);
    ComPtr<ID2D1LinearGradientBrush> br;
    dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({from.x, from.y}, {to.x, to.y}), coll.Get(), &br);
    dc_->FillRectangle(r.d2d(), br.Get());
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const std::pair<float, Color>* stops, size_t count) {
    if (r.empty() || !stops || count == 0) return;
    constexpr size_t kMax = 32;
    D2D1_GRADIENT_STOP s[kMax];
    const UINT n = static_cast<UINT>(std::min(count, kMax));
    for (UINT i = 0; i < n; ++i) s[i] = {stops[i].first, stops[i].second.d2d()};
    ID2D1GradientStopCollection* coll = g_shared.gradient(dc_, s, n);
    if (!coll) return;
    ComPtr<ID2D1LinearGradientBrush> br;
    if (FAILED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({from.x, from.y}, {to.x, to.y}), coll,
                                              &br)))
        return;
    dc_->FillRectangle(r.d2d(), br.Get());
}

void Canvas::fillRadialGradient(const Rect& r, Point c, float radius, const Color& inner, const Color& outer) {
    if (r.empty()) return;
    const D2D1_GRADIENT_STOP stops[] = {{0.f, inner.d2d()}, {1.f, outer.d2d()}};
    ComPtr<ID2D1GradientStopCollection> coll;
    dc_->CreateGradientStopCollection(stops, 2, &coll);
    ComPtr<ID2D1RadialGradientBrush> br;
    dc_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({c.x, c.y}, {0, 0}, radius, radius), coll.Get(),
                                   &br);
    dc_->FillRectangle(r.d2d(), br.Get());
}

// --- text ----------------------------------------------------------------------------------------

void Canvas::text(TextLayout* layout, float x, float y, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    // Snap the origin to whole pixels: sharper glyphs and no shimmer while scrolling.
    x = std::round(x * scale_) / scale_;
    y = std::round(y * scale_) / scale_;
    dc_->DrawTextLayout({x, y}, layout, brush(c), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

void Canvas::text(Text& t, const Rect& r, const Color& c, VAlign valign) {
    if (t.empty() || r.w <= 0) return;
    auto* l = t.layout(r.w);
    if (!l) return;
    float y = r.y;
    if (valign != VAlign::Top) {
        DWRITE_TEXT_METRICS m{};
        l->GetMetrics(&m);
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
        DWRITE_TEXT_METRICS m{};
        l->GetMetrics(&m);
        y = valign == VAlign::Center ? r.y + (r.h - m.height) * 0.5f : r.bottom() - m.height;
    }
    text(l.Get(), r.x, y, c);
}

// --- icons & images -------------------------------------------------------------------------------

void Canvas::icon(std::string_view name, const Rect& r, const Color& c) { Icons::draw(dc_, name, r, c, scale_); }

void Canvas::iconColored(std::string_view name, const Rect& r, float opacity) {
    Icons::drawColored(dc_, name, r, scale_, opacity);
}

void Canvas::iconRecolored(std::string_view name, const Rect& r, const Color& key, const Color& color) {
    Icons::drawRecolored(dc_, name, r, scale_, key, color);
}

void Canvas::image(Bitmap* bmp, const Rect& r, float radius, float opacity) {
    if (!bmp || r.empty()) return;
    const auto sz = bmp->GetSize();   // DIPs at 96 dpi == pixels
    // Center-crop source to the destination aspect.
    const float dstAspect = r.w / r.h, srcAspect = sz.width / sz.height;
    D2D1_RECT_F src{0, 0, sz.width, sz.height};
    if (srcAspect > dstAspect) {
        const float w = sz.height * dstAspect;
        src.left = (sz.width - w) * 0.5f;
        src.right = src.left + w;
    } else if (srcAspect < dstAspect) {
        const float h = sz.width / dstAspect;
        src.top = (sz.height - h) * 0.5f;
        src.bottom = src.top + h;
    }
    if (radius <= 0.5f) {
        dc_->DrawBitmap(bmp, r.d2d(), opacity, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src);
        return;
    }
    // Rounded: bitmap brush mapped onto the rect (antialiased edges, no layer).
    auto* br = g_shared.bitmapBrush.Get();
    br->SetBitmap(bmp);
    br->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    br->SetOpacity(opacity);
    const float sx = r.w / (src.right - src.left), sy = r.h / (src.bottom - src.top);
    br->SetTransform(D2D1::Matrix3x2F::Translation(-src.left, -src.top) * D2D1::Matrix3x2F::Scale(sx, sy) *
                     D2D1::Matrix3x2F::Translation(r.x, r.y));
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), br);
    br->SetBitmap(nullptr);
}

void Canvas::imageCircle(Bitmap* bmp, const Rect& r, float opacity) {
    if (!bmp) return;
    image(bmp, r, std::min(r.w, r.h) * 0.5f, opacity);
}

void Canvas::drawBitmap(Bitmap* bmp, const Rect& dst, float opacity, Interp interp, const Rect* src) {
    if (!bmp || dst.empty()) return;
    static constexpr D2D1_INTERPOLATION_MODE kModes[] = {D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_INTERPOLATION_MODE_LINEAR,
                                                         D2D1_INTERPOLATION_MODE_CUBIC, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC};
    const D2D1_RECT_F s = src ? src->d2d() : D2D1_RECT_F{};
    dc_->DrawBitmap(bmp, dst.d2d(), opacity, kModes[static_cast<int>(interp)], src ? &s : nullptr);
}

void Canvas::fillTiled(const Rect& r, Bitmap* tile, float opacity) {
    auto* br = g_shared.tileBrush.Get();
    if (!tile || !br || r.empty()) return;
    br->SetBitmap(tile);
    br->SetOpacity(opacity);
    br->SetTransform(D2D1::Matrix3x2F::Scale(1.f / scale_, 1.f / scale_));   // one texel per device pixel
    dc_->FillRectangle(r.d2d(), br);
    br->SetBitmap(nullptr);
}

void Canvas::skeleton(const Rect& r, float radius, double nowMs) {
    const auto& c = colors();
    fillRounded(r, radius, c.skeletonBase);
    if (nowMs < 0) return;   // static (reduced motion)
    // The band is placed in window space (the target's DIPs), so every placeholder on screen shimmers in step: one
    // band crossing the page, not one per block. Map its center into the current transform's x.
    const D2D1_SIZE_F size = dc_->GetSize();
    float bandW = 0;
    const float wx = skeletonBand(nowMs, size.width, &bandW);
    D2D1_MATRIX_3X2_F m;
    dc_->GetTransform(&m);
    const float sx = std::abs(m._11) > 1e-4f ? m._11 : 1.f;
    const float cx = (wx - m._31) / sx, half = bandW * 0.5f / sx;
    if (cx + half < r.x || cx - half > r.right()) return;   // the band is elsewhere
    const D2D1_GRADIENT_STOP stops[] = {{0.f, c.skeletonBase.withAlpha(0).d2d()},
                                        {0.5f, (c.skeletonShine.mulAlpha(0.6f)).d2d()},
                                        {1.f, c.skeletonBase.withAlpha(0).d2d()}};
    ComPtr<ID2D1GradientStopCollection> coll;
    dc_->CreateGradientStopCollection(stops, 3, &coll);
    ComPtr<ID2D1LinearGradientBrush> br;
    dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({cx - half, 0}, {cx + half, 0}), coll.Get(), &br);
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), br.Get());
}

// --- effects ---------------------------------------------------------------------------------------

void Canvas::shadow(const Rect& r, float radius, float blur, float offsetY, const Color& c) {
    if (c.a <= 0.001f) return;
    ComPtr<ID2D1CommandList> list;
    if (FAILED(dc_->CreateCommandList(&list))) return;
    ComPtr<ID2D1Image> old;
    dc_->GetTarget(&old);
    D2D1_MATRIX_3X2_F oldT;
    dc_->GetTransform(&oldT);
    dc_->SetTarget(list.Get());
    dc_->SetTransform(D2D1::Matrix3x2F::Identity());
    ComPtr<ID2D1SolidColorBrush> black;
    dc_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &black);
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), black.Get());
    list->Close();
    dc_->SetTarget(old.Get());
    dc_->SetTransform(oldT);

    auto* fx = g_shared.shadow.Get();
    fx->SetInput(0, list.Get());
    fx->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, blur / 3.f);
    fx->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(c.r, c.g, c.b, c.a));
    dc_->DrawImage(fx, D2D1::Point2F(0, offsetY));
    fx->SetInput(0, nullptr);
}

void Canvas::blurredImage(Bitmap* bmp, const Rect& r, float blurDip, float scale, float saturation) {
    if (!bmp || r.empty()) return;
    const auto sz = bmp->GetSize();
    // Scale the (square) art to cover r * scale, then blur + saturate.
    const float cover = std::max(r.w / sz.width, r.h / sz.height) * scale;
    auto* sc = g_shared.scale.Get();
    sc->SetInput(0, bmp);
    sc->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(cover, cover));
    sc->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_LINEAR);
    auto* sat = g_shared.saturation.Get();
    sat->SetInputEffect(0, sc);
    sat->SetValue(D2D1_SATURATION_PROP_SATURATION, saturation);
    auto* bl = g_shared.blur.Get();
    bl->SetInputEffect(0, sat);
    bl->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, blurDip / 3.f);
    bl->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
    bl->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
    const float w = sz.width * cover, h = sz.height * cover;
    pushClip(r);
    dc_->DrawImage(bl, D2D1::Point2F(r.cx() - w * 0.5f, r.cy() - h * 0.5f));
    popClip();
    sc->SetInput(0, nullptr);
}

// --- state -------------------------------------------------------------------------------------------

void Canvas::pushClip(const Rect& r) {
    dc_->PushAxisAlignedClip(r.d2d(), D2D1_ANTIALIAS_MODE_ALIASED);
    clips_.push_back({clips_.back().r.intersect(r), true});
}

void Canvas::popClip() {
    if (clips_.size() <= 1 || !clips_.back().axisClip) return;
    dc_->PopAxisAlignedClip();
    clips_.pop_back();
}

void Canvas::pushRoundedClip(const Rect& r, float radius) {
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    Device::get().d2dFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r.d2d(), radius, radius), &geo);
    dc_->PushLayer(D2D1::LayerParameters1(r.d2d(), geo.Get()), nullptr);
    ++layerDepth_;
}

void Canvas::popLayer() {
    if (layerDepth_ <= 0) return;
    if (!surfaceGroups_.empty() && surfaceGroups_.back() == layerDepth_) surfaceGroups_.pop_back();
    dc_->PopLayer();
    --layerDepth_;
}

void Canvas::pushSurfaceGroup(float opacity) {
    pushOpacity(opacity);
    surfaceGroups_.push_back(layerDepth_);
}

void Canvas::pushOpacity(float opacity) {
    dc_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                          D2D1::IdentityMatrix(), opacity),
                   nullptr);
    ++layerDepth_;
}

void Canvas::pushTransform(const Matrix& m) {
    D2D1_MATRIX_3X2_F cur;
    dc_->GetTransform(&cur);
    transforms_.push_back(cur);
    const auto local = *D2D1::Matrix3x2F::ReinterpretBaseType(&m);
    dc_->SetTransform(local * *D2D1::Matrix3x2F::ReinterpretBaseType(&cur));
    // Map the visible rect into the new local space (inverse transform, axis-aligned bounds).
    auto inv = local;
    Rect vis = clips_.back().r;
    if (inv.Invert()) {
        const D2D1_POINT_2F a = inv.TransformPoint({vis.x, vis.y});
        const D2D1_POINT_2F b = inv.TransformPoint({vis.right(), vis.bottom()});
        vis = {std::min(a.x, b.x), std::min(a.y, b.y), std::abs(b.x - a.x), std::abs(b.y - a.y)};
    }
    clips_.push_back({vis, false});
}

void Canvas::popTransform() {
    if (transforms_.empty() || clips_.back().axisClip) return;
    dc_->SetTransform(transforms_.back());
    transforms_.pop_back();
    clips_.pop_back();
}

void Canvas::pushScale(float s, Point c) { pushTransform(D2D1::Matrix3x2F::Scale(s, s, {c.x, c.y})); }

// ---- Offscreen ----------------------------------------------------------------------------------------------------

struct Offscreen::Impl {
    ComPtr<ID2D1Bitmap1> target;
    ComPtr<ID2D1Image> oldTarget;
    D2D1_MATRIX_3X2_F oldTransform{};
    float oldDpiX = 96, oldDpiY = 96;
    std::unique_ptr<Canvas> canvas;
};

Offscreen::Offscreen(int widthPx, int heightPx, float scale)
    : impl_(std::make_unique<Impl>()), w_(std::max(0, widthPx)), h_(std::max(0, heightPx)), scale_(scale) {}

Offscreen::~Offscreen() {
    if (impl_->canvas) end();
}

Canvas* Offscreen::begin() {
    auto& dev = Device::get();
    dev.ensure();
    auto* dc = dev.resourceContext();
    if (!dc || w_ <= 0 || h_ <= 0) return nullptr;
    const auto fmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const float dpi = 96.f * scale_;
    impl_->target.Reset();
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(w_), static_cast<UINT32>(h_)), nullptr, 0,
                                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmt, dpi, dpi), &impl_->target)))
        return nullptr;
    dc->GetTarget(&impl_->oldTarget);
    dc->GetTransform(&impl_->oldTransform);
    dc->GetDpi(&impl_->oldDpiX, &impl_->oldDpiY);
    dc->SetTarget(impl_->target.Get());
    dc->SetDpi(dpi, dpi);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    impl_->canvas = std::make_unique<Canvas>(dc, scale_);
    return impl_->canvas.get();
}

bool Offscreen::end() {
    if (!impl_->canvas) return false;
    impl_->canvas.reset();
    auto* dc = Device::get().resourceContext();
    const HRESULT hr = dc->EndDraw();
    dc->SetTarget(impl_->oldTarget.Get());
    dc->SetDpi(impl_->oldDpiX, impl_->oldDpiY);
    dc->SetTransform(impl_->oldTransform);
    impl_->oldTarget.Reset();
    if (FAILED(hr)) {
        Device::get().lost(hr);
        impl_->target.Reset();
        return false;
    }
    return true;
}

BitmapPtr Offscreen::bitmap() const { return impl_->target; }

bool Offscreen::pixels(Pixels& out) const {
    auto* dc = Device::get().resourceContext();
    if (!impl_->target || !dc) return false;
    const auto fmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1Bitmap1> cpu;
    const D2D1_SIZE_U size = D2D1::SizeU(static_cast<UINT32>(w_), static_cast<UINT32>(h_));
    if (FAILED(dc->CreateBitmap(size, nullptr, 0,
                                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt),
                                &cpu)))
        return false;
    const D2D1_POINT_2U origin{0, 0};
    const D2D1_RECT_U src{0, 0, size.width, size.height};
    if (FAILED(cpu->CopyFromBitmap(&origin, impl_->target.Get(), &src))) return false;
    D2D1_MAPPED_RECT m{};
    if (FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &m))) return false;
    out.width = w_;
    out.height = h_;
    out.stride = w_ * 4;
    out.bgra.resize(static_cast<size_t>(out.stride) * h_);
    for (int y = 0; y < h_; ++y)
        std::memcpy(out.bgra.data() + static_cast<size_t>(y) * out.stride, m.bits + static_cast<size_t>(y) * m.pitch,
                    static_cast<size_t>(out.stride));
    cpu->Unmap();
    return true;
}

} // namespace st::gfx
