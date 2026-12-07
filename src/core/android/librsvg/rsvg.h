#pragma once
// Android (src/core/android comes before the system headers): librsvg's 2.46+ calls the shared code uses
// (rsvg_handle_render_document, rsvg_handle_get_intrinsic_dimensions) over 2.40, the last C release, which vcpkg builds.
#include_next <librsvg/rsvg.h>

#if !LIBRSVG_CHECK_VERSION(2, 46, 0)
#include <cairo.h>

#include <algorithm>

struct RsvgRectangle {
    double x, y, width, height;
};
struct RsvgLength {
    double length;
    int unit;
};

// ponytail: 2.40 gives only the document's width / height, taken as its viewBox (true for the app's icons, which
// have no other size); a document whose width / height differ from its viewBox gets the wrong aspect here.
inline void rsvg_handle_get_intrinsic_dimensions(RsvgHandle* h, gboolean* hasW, RsvgLength* w, gboolean* hasH,
                                                 RsvgLength* hh, gboolean* hasVb, RsvgRectangle* vb) {
    RsvgDimensionData d{};
    rsvg_handle_get_dimensions(h, &d);
    *hasW = *hasH = FALSE;
    *w = *hh = {};
    *hasVb = d.width > 0 && d.height > 0;
    *vb = {0, 0, static_cast<double>(d.width), static_cast<double>(d.height)};
}

// The document fitted into the viewport, centered (SVG's default preserveAspectRatio, xMidYMid meet).
inline gboolean rsvg_handle_render_document(RsvgHandle* h, cairo_t* cr, const RsvgRectangle* vp, GError**) {
    RsvgDimensionData d{};
    rsvg_handle_get_dimensions(h, &d);
    if (d.width <= 0 || d.height <= 0) return FALSE;
    const double s = std::min(vp->width / d.width, vp->height / d.height);
    cairo_save(cr);
    cairo_translate(cr, vp->x + (vp->width - d.width * s) / 2, vp->y + (vp->height - d.height * s) / 2);
    cairo_scale(cr, s, s);
    const gboolean ok = rsvg_handle_render_cairo(h, cr);
    cairo_restore(cr);
    return ok;
}
#endif
