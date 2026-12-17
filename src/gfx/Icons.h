#pragma once
// SVG icons from assets/icons/{12,14,16,18,20,24} (one thin-outline set, written by tools/icons.py; the rules are in
// docs/DEVELOPMENT.md "Icons"). Each icon is rasterised ONCE per pixel size into a small alpha mask
// (ID2D1SvgDocument -> bitmap) and then drawn with FillOpacityMask using any brush, so tinting/animated colors cost
// nothing and memory stays tiny (24x24 mask = 2.3 KB).
//
// Names: "play" (picks the pixel grid for the size, gfx/IconGrid.h; strokes stay >= 1 device pixel; the old
// "<name>-thin" names still work) or a full asset path without extension, e.g. "animations/equalizer/frame-03",
// "logo/logo-mark" (drawn in its own colors via drawColored).
//
// Linux (Icons_rsvg.cpp): the same files rendered with librsvg into cached A8-like masks per pixel size, painted through
// cairo_mask with any color; recoloring and the stroke floor edit the SVG source before it is parsed.
#include "gfx/Device.h"
#include "gfx/Types.h"

#include <string_view>

#ifdef ST_NATIVE_MAC
typedef struct CGContext* CGContextRef;
#elif !defined(_WIN32)
typedef struct _cairo cairo_t;
#endif
#ifdef ST_SKIA
class SkCanvas;
#endif

namespace st::gfx {

class Icons {
public:
#ifdef ST_NATIVE_MAC
    static void draw(CGContextRef ctx, std::string_view name, const Rect& r, const Color& color, float scale);
    static void drawColored(CGContextRef ctx, std::string_view name, const Rect& r, float scale, float opacity = 1.f);
    static void drawRecolored(CGContextRef ctx, std::string_view name, const Rect& r, float scale, const Color& key,
                              const Color& color);
#elif !defined(_WIN32)
    // `cr` draws in DIPs scaled by `scale` (the Canvas's state); the masks are placed on whole device pixels.
    static void draw(cairo_t* cr, std::string_view name, const Rect& r, const Color& color, float scale);
    static void drawColored(cairo_t* cr, std::string_view name, const Rect& r, float scale, float opacity = 1.f);
    static void drawRecolored(cairo_t* cr, std::string_view name, const Rect& r, float scale, const Color& key,
                              const Color& color);
#ifdef ST_SKIA
    // Android (Canvas_skia): the same cached rasters as images; documents drawn from a raster of their own.
    static void draw(SkCanvas* canvas, std::string_view name, const Rect& r, const Color& color, float scale);
    static void drawColored(SkCanvas* canvas, std::string_view name, const Rect& r, float scale, float opacity = 1.f);
    static void drawRecolored(SkCanvas* canvas, std::string_view name, const Rect& r, float scale, const Color& key,
                              const Color& color);
#endif
#else
    // Tinted icon inside `r` (square). Pixel-snapped.
    static void draw(ID2D1DeviceContext5* dc, std::string_view name, const Rect& r, const Color& color, float scale);
    static void draw(ID2D1DeviceContext5* dc, std::string_view name, const Rect& r, ID2D1Brush* brush, float scale);
    // Multi-color SVG (logo, placeholders) drawn with its own colors: a cached bitmap up to 96 px, larger ones (cover
    // placeholders) straight from the parsed document, so no bitmap per size is kept.
    static void drawColored(ID2D1DeviceContext5* dc, std::string_view name, const Rect& r, float scale,
                            float opacity = 1.f);
    // A multi-color SVG with one of its colors swapped: every element filled with `key` (e.g. the logo mark's own
    // accent) is painted in `color`, the rest keeps its colors. Drawn from the SVG document itself (parsed once per
    // device, the fills set when the color changes), so a color that moves every frame (the accent cross-fade) costs
    // no rasterization. `r` is the square the document's viewBox fills; its origin is pixel-snapped.
    static void drawRecolored(ID2D1DeviceContext5* dc, std::string_view name, const Rect& r, float scale, const Color& key,
                              const Color& color);
#endif
    static void clear();           // drop all cached masks (device loss / DPI change)
    static size_t memoryBytes();
    static size_t count();         // cached masks + parsed recolorable documents (dev reports)
};

} // namespace st::gfx
