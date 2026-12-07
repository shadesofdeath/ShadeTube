#include "gfx/Icons.h"

// Icons on Linux: the same SVG files as Windows, rendered by librsvg. Tinted icons are 8-bit alpha masks rasterised
// once per pixel size and painted through cairo_mask in any color; multi-color art is a cached bitmap up to 256 px and
// drawn from the document above that; recolored art (the logo mark's accent) is drawn from a document whose keyed fills
// were rewritten for the color. The stroke floor (strokes >= 1 device pixel below a grid's own size) edits the source's
// stroke-width attributes before it is parsed, as Icons_d2d does on the parsed document.

#include "core/Log.h"
#include "core/Resources.h"
#include "core/Utf.h"
#include "gfx/IconGrid.h"

#include <cairo.h>
#include <librsvg/rsvg.h>

#ifdef ST_SKIA
#include "include/core/SkCanvas.h"
#include "include/core/SkImage.h"
#endif

#include <cmath>
#include <cstdio>
#include <format>
#include <string>
#include <unordered_map>

namespace st::gfx {

namespace {

constexpr int kMaxCachedColoredPx = 256;

struct Entry {
    cairo_surface_t* surface = nullptr;   // A8 (masks) or ARGB32 (colored)
    size_t bytes = 0;
#ifdef ST_SKIA
    sk_sp<SkImage> image;                 // the surface as an image (made on the first draw)
#endif
};
std::unordered_map<std::string, Entry> g_cache;
struct SvgEntry {
    RsvgHandle* handle = nullptr;
    std::string source;              // the file, keyed fills marked
    Color color{-1, -1, -1, -1};     // the fill the handle has now
    float aspect = 1;
};
std::unordered_map<std::string, SvgEntry> g_svgs;
size_t g_bytes = 0;
#ifdef ST_SKIA
struct Recolored {   // a recolored document's last raster (the color moves while the accent cross-fades)
    Color color{-1, -1, -1, -1};
    int w = 0, h = 0;
    sk_sp<SkImage> image;
};
std::unordered_map<std::string, Recolored> g_recolored;
#endif

void hookRelease() {
    static const int hook = Device::get().addReleaseHook([] { Icons::clear(); });
    (void)hook;
}

std::string_view loadFile(std::string_view name, int grid) {
    return res::load(toWide(std::format("icons/{}/{}.svg", grid, name)));
}

std::string_view loadSource(std::string_view name, int px) {
    if (name.find('/') != std::string_view::npos) return res::load(toWide(std::string(name) + ".svg"));
    for (int grid : icongrid::order(px))
        if (auto data = loadFile(name, grid); !data.empty()) return data;
    std::string buf;
    if (const auto current = icongrid::legacy(name, buf); !current.empty())
        for (int grid : icongrid::order(px))
            if (auto data = loadFile(current, grid); !data.empty()) return data;
    return {};
}

RsvgHandle* parse(std::string_view data) {
    GError* err = nullptr;
    RsvgHandle* h = rsvg_handle_new_from_data(reinterpret_cast<const guint8*>(data.data()), data.size(), &err);
    if (err) g_error_free(err);
    if (h) rsvg_handle_set_dpi(h, 96);
    return h;
}

float viewBoxHeight(RsvgHandle* h, float* aspect) {
    gboolean hasW = FALSE, hasH = FALSE, hasVb = FALSE;
    RsvgLength w{}, hh{};
    RsvgRectangle vb{};
    rsvg_handle_get_intrinsic_dimensions(h, &hasW, &w, &hasH, &hh, &hasVb, &vb);
    if (!hasVb || vb.height <= 0) vb = {0, 0, 24, 24};
    if (aspect) *aspect = static_cast<float>(vb.width / vb.height);
    return static_cast<float>(vb.height);
}

// Every stroke-width="w" with w < `floor` raised to `floor` (viewBox units).
std::string withStrokeFloor(std::string_view svg, float floor) {
    std::string out;
    out.reserve(svg.size() + 32);
    constexpr std::string_view kAttr = "stroke-width=\"";
    size_t at = 0;
    while (true) {
        const size_t p = svg.find(kAttr, at);
        if (p == std::string_view::npos) break;
        const size_t v = p + kAttr.size();
        const size_t e = svg.find('"', v);
        if (e == std::string_view::npos) break;
        out.append(svg.substr(at, v - at));
        const std::string value(svg.substr(v, e - v));
        char* end = nullptr;
        const float w = std::strtof(value.c_str(), &end);
        if (end != value.c_str() && w > 0 && w < floor) out += std::format("{:.4f}", floor);
        else out += value;
        at = e;
    }
    out.append(svg.substr(at));
    return out;
}

std::string hex(const Color& c) {
    auto b = [](float v) { return static_cast<int>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
    return std::format("#{:02X}{:02X}{:02X}", b(c.r), b(c.g), b(c.b));
}

// fill="<key>" -> fill="<color>" (with its alpha as fill-opacity) in the source text.
std::string recolor(const std::string& svg, const Color& key, const Color& color) {
    const std::string from = "fill=\"" + hex(key) + "\"";
    std::string fromLower = from;
    for (char& ch : fromLower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    fromLower.replace(0, 4, "fill");
    const std::string to = "fill=\"" + hex(color) + "\"" +
                           (color.a < 0.999f ? std::format(" fill-opacity=\"{:.3f}\"", std::max(0.f, color.a)) : "");
    std::string out;
    out.reserve(svg.size() + 64);
    size_t at = 0;
    while (true) {
        size_t p = svg.find(from, at);
        const size_t q = svg.find(fromLower, at);
        if (q != std::string::npos && (p == std::string::npos || q < p)) p = q;
        if (p == std::string::npos) break;
        out.append(svg, at, p - at);
        out += to;
        at = p + from.size();
    }
    out.append(svg, at, std::string::npos);
    return out;
}

cairo_surface_t* rasterize(std::string_view name, int px, bool mask) {
    const auto data = loadSource(name, px);
    if (data.empty()) {
        ST_LOG_WARN("icons", "missing icon '{}'", std::string(name));
        return nullptr;
    }
    RsvgHandle* h = parse(data);
    if (!h) return nullptr;
    float aspect = 1;
    const float vbH = viewBoxHeight(h, &aspect);
    if (name.find('/') == std::string_view::npos && vbH > static_cast<float>(px)) {
        g_object_unref(h);
        h = parse(withStrokeFloor(data, vbH / static_cast<float>(px)));
        if (!h) return nullptr;
    }
    const int w = std::max(1, static_cast<int>(std::lround(px * aspect)));
    cairo_surface_t* s = cairo_image_surface_create(mask ? CAIRO_FORMAT_A8 : CAIRO_FORMAT_ARGB32, w, px);
    cairo_t* cr = cairo_create(s);
    const RsvgRectangle viewport{0, 0, static_cast<double>(w), static_cast<double>(px)};
    GError* err = nullptr;
    rsvg_handle_render_document(h, cr, &viewport, &err);
    if (err) g_error_free(err);
    cairo_destroy(cr);
    g_object_unref(h);
    cairo_surface_flush(s);
    return s;
}

Entry* lookupEntry(std::string_view name, int px, bool mask) {
    std::string key(name);
    key += mask ? '@' : '#';
    key += std::to_string(px);
    if (auto it = g_cache.find(key); it != g_cache.end()) return &it->second;
    hookRelease();
    cairo_surface_t* s = rasterize(name, px, mask);
    if (!s) return nullptr;
    Entry e{s, static_cast<size_t>(cairo_image_surface_get_stride(s)) * cairo_image_surface_get_height(s)};
    g_bytes += e.bytes;
    return &(g_cache[key] = std::move(e));
}

cairo_surface_t* lookup(std::string_view name, int px, bool mask) {
    Entry* e = lookupEntry(name, px, mask);
    return e ? e->surface : nullptr;
}

SvgEntry* loadDocument(std::string_view name, const Color& key) {
    const std::string id = std::string(name) + "#" + hex(key);
    auto& e = g_svgs[id];
    if (e.handle || !e.source.empty()) return e.handle ? &e : nullptr;
    hookRelease();
    const auto data = loadSource(name, 24);
    if (data.empty()) {
        ST_LOG_WARN("icons", "missing icon '{}'", std::string(name));
        return nullptr;
    }
    e.source.assign(data);
    e.handle = parse(e.source);
    if (!e.handle) return nullptr;
    viewBoxHeight(e.handle, &e.aspect);
    return &e;
}

// The document filling `r` (its viewBox scales the drawing to the viewport), origin pixel-snapped.
void drawDocument(cairo_t* cr, RsvgHandle* h, const Rect& r, float scale) {
    cairo_save(cr);
    const RsvgRectangle viewport{std::round(r.x * scale) / scale, std::round(r.y * scale) / scale, r.w, r.h};
    GError* err = nullptr;
    rsvg_handle_render_document(h, cr, &viewport, &err);
    if (err) g_error_free(err);
    cairo_restore(cr);
}

// A device-pixel surface placed at the pixel-snapped `box` origin (DIPs; `scale` pixels each).
void place(cairo_t* cr, float x, float y, float scale) {
    cairo_translate(cr, std::round(x * scale) / scale, std::round(y * scale) / scale);
    cairo_scale(cr, 1.0 / scale, 1.0 / scale);
}

} // namespace

void Icons::draw(cairo_t* cr, std::string_view name, const Rect& r, const Color& color, float scale) {
    if (color.a <= 0.001f) return;
    const int px = static_cast<int>(std::round(std::min(r.w, r.h) * scale));
    if (px <= 0) return;
    cairo_surface_t* mask = lookup(name, px, true);
    if (!mask) return;
    const float w = static_cast<float>(cairo_image_surface_get_width(mask)), h = static_cast<float>(px);
    const Rect box = r.center(w / scale, h / scale);
    cairo_save(cr);
    place(cr, box.x, box.y, scale);
    cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
    cairo_mask_surface(cr, mask, 0, 0);
    cairo_restore(cr);
}

void Icons::drawColored(cairo_t* cr, std::string_view name, const Rect& r, float scale, float opacity) {
    const int px = static_cast<int>(std::round(r.h * scale));
    if (px <= 0 || opacity <= 0.001f) return;
    if (px > kMaxCachedColoredPx && opacity >= 0.999f) {   // large artwork: from the document, no bitmap per size
        if (SvgEntry* e = loadDocument(name, Color{-1, -1, -1, -1})) {
            drawDocument(cr, e->handle, {r.x, r.cy() - r.h * 0.5f, r.h * e->aspect, r.h}, scale);
            return;
        }
    }
    cairo_surface_t* bmp = lookup(name, px, false);
    if (!bmp) return;
    const float w = static_cast<float>(cairo_image_surface_get_width(bmp)), h = static_cast<float>(px);
    cairo_save(cr);
    place(cr, r.x, r.cy() - h / scale * 0.5f, scale);
    cairo_set_source_surface(cr, bmp, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_clip(cr);
    cairo_paint_with_alpha(cr, opacity);
    cairo_restore(cr);
}

void Icons::drawRecolored(cairo_t* cr, std::string_view name, const Rect& r, float scale, const Color& key,
                          const Color& color) {
    if (r.w <= 0 || r.h <= 0) return;
    SvgEntry* e = loadDocument(name, key);
    if (!e) return;
    if (!(color == e->color)) {
        if (RsvgHandle* h = parse(recolor(e->source, key, color))) {
            g_object_unref(e->handle);
            e->handle = h;
        }
        e->color = color;
    }
    drawDocument(cr, e->handle, r, scale);
}

#ifdef ST_SKIA
sk_sp<SkImage> wrapSurface(cairo_surface_t* s);   // Canvas_skia.cpp

namespace {
// A device-pixel image at the pixel-snapped origin (x, y) in DIPs.
void drawPlaced(SkCanvas* canvas, const sk_sp<SkImage>& image, float x, float y, float scale, const SkPaint* paint) {
    canvas->save();
    canvas->translate(std::round(x * scale) / scale, std::round(y * scale) / scale);
    canvas->scale(1.f / scale, 1.f / scale);
    canvas->drawImage(image, 0, 0, SkSamplingOptions(SkFilterMode::kLinear), paint);
    canvas->restore();
}

const sk_sp<SkImage>& imageOf(Entry& e) {
    if (!e.image) e.image = wrapSurface(e.surface);
    return e.image;
}
} // namespace

void Icons::draw(SkCanvas* canvas, std::string_view name, const Rect& r, const Color& color, float scale) {
    if (color.a <= 0.001f) return;
    const int px = static_cast<int>(std::round(std::min(r.w, r.h) * scale));
    if (px <= 0) return;
    Entry* e = lookupEntry(name, px, true);
    if (!e || !imageOf(*e)) return;
    const float w = static_cast<float>(e->image->width()), h = static_cast<float>(px);
    const Rect box = r.center(w / scale, h / scale);
    SkPaint p(SkColor4f{color.r, color.g, color.b, std::min(color.a, 1.f)});   // an alpha image takes the color
    drawPlaced(canvas, e->image, box.x, box.y, scale, &p);
}

void Icons::drawColored(SkCanvas* canvas, std::string_view name, const Rect& r, float scale, float opacity) {
    const int px = static_cast<int>(std::round(r.h * scale));
    if (px <= 0 || opacity <= 0.001f) return;
    Entry* e = lookupEntry(name, px, false);
    if (!e || !imageOf(*e)) return;
    SkPaint p;
    p.setAlphaf(std::min(opacity, 1.f));
    drawPlaced(canvas, e->image, r.x, r.cy() - static_cast<float>(px) / scale * 0.5f, scale, &p);
}

void Icons::drawRecolored(SkCanvas* canvas, std::string_view name, const Rect& r, float scale, const Color& key,
                          const Color& color) {
    if (r.w <= 0 || r.h <= 0) return;
    const int w = std::max(1, static_cast<int>(std::lround(r.w * scale)));
    const int h = std::max(1, static_cast<int>(std::lround(r.h * scale)));
    Recolored& rc = g_recolored[std::string(name) + "#" + hex(key)];
    if (!rc.image || !(rc.color == color) || rc.w != w || rc.h != h) {
        SvgEntry* e = loadDocument(name, key);
        if (!e) return;
        RsvgHandle* doc = parse(recolor(e->source, key, color));
        if (!doc) return;
        cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        cairo_t* cr = cairo_create(s);
        const RsvgRectangle viewport{0, 0, static_cast<double>(w), static_cast<double>(h)};
        GError* err = nullptr;
        rsvg_handle_render_document(doc, cr, &viewport, &err);
        if (err) g_error_free(err);
        cairo_destroy(cr);
        g_object_unref(doc);
        rc = {color, w, h, wrapSurface(s)};
        cairo_surface_destroy(s);   // the image holds it
        if (!rc.image) return;
    }
    drawPlaced(canvas, rc.image, r.x, r.y, scale, nullptr);
}
#endif

void Icons::clear() {
#ifdef ST_SKIA
    g_recolored.clear();
#endif
    for (auto& [k, e] : g_cache) cairo_surface_destroy(e.surface);
    g_cache.clear();
    for (auto& [k, e] : g_svgs)
        if (e.handle) g_object_unref(e.handle);
    g_svgs.clear();
    g_bytes = 0;
}

size_t Icons::memoryBytes() { return g_bytes; }
size_t Icons::count() { return g_cache.size() + g_svgs.size(); }

} // namespace st::gfx
