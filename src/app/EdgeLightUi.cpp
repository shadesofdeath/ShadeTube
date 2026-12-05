// Kenar ışığı on screen: the beam drawn along the main window's edge (see EdgeLight.h for the shape and the rules).
//
// Each piece of the beam on an edge is one rectangle per band filled with a linear gradient through the tail's
// brightness, laid along the edge's line from the head to the tail's end (the head's ramp exact, then a stop every 5 %):
// the stops stay the same while it travels, so Direct2D makes no new gradient a frame. A piece in a corner is one arc
// per band at the brightness of its middle (a corner is ~13 DIPs of a beam of up to 480), clipped to the corner's box so
// the arcs' round caps end exactly where the edges' rectangles begin. 3 bands: at most ~15 fills a frame.
#include "app/EdgeLightUi.h"

#include "app/AppContext.h"
#include "core/Settings.h"
#include "gfx/Canvas.h"
#include "gfx/Theme.h"
#include "player/Player.h"
#include "ui/Anim.h"
#include "ui/Micro.h"
#include "ui/Window.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace st::app {

namespace {

using edgelight::Perimeter;
using edgelight::Piece;

// One band's brightness along the whole beam as gradient stops from its head (0) to the end of its tail (1): the
// head's ramp exact (its start, middle, peak), then a stop every 5 %. 22 stops. They depend only on the colour and the
// opacity, so while the beam travels at full visibility they stay the same frame after frame.
constexpr size_t kStops = 22;

void beamStops(std::pair<float, gfx::Color> (&out)[kStops], const gfx::Color& accent, float alpha) {
    size_t n = 0;
    const auto add = [&](float d) {
        if (n < kStops) out[n++] = {d, edgelight::beamColor(accent, alpha * edgelight::tailAlpha(d))};
    };
    add(0);
    add(edgelight::kHeadFrac * 0.5f);
    add(edgelight::kHeadFrac);
    for (int k = 1; k <= 18; ++k) add(edgelight::kHeadFrac + 0.05f * static_cast<float>(k));   // .. 0.98
    add(1);
}

// An edge piece: one rectangle per band, filled with the band's gradient laid along the edge's line from where the
// head is to where the tail ends (both may lie past the piece, round a corner: the line is extended). Pieces of one
// edge thus share the stops, only the gradient's ends move.
void paintEdge(gfx::Canvas& c, const Perimeter& edge, const Piece& piece, float head, float beam,
               const std::pair<float, gfx::Color> (&stops)[std::size(edgelight::kBands)][kStops]) {
    if (!(piece.s1 - piece.s0 > 0.01f)) return;
    const float sMid = (piece.s0 + piece.s1) * 0.5f;
    for (size_t b = 0; b < std::size(edgelight::kBands); ++b) {
        const edgelight::Band& band = edgelight::kBands[b];
        const edgelight::Sample m = edge.at(sMid, (band.inset0 + band.inset1) * 0.5f);   // a point well inside the edge
        const gfx::Point from{m.point.x + m.tangent.x * (head - sMid), m.point.y + m.tangent.y * (head - sMid)};
        const gfx::Point to{m.point.x + m.tangent.x * (head - beam - sMid), m.point.y + m.tangent.y * (head - beam - sMid)};
        c.fillLinearGradient(edge.band(piece, band.inset0, band.inset1), from, to, stops[b], kStops);
    }
}

void paintCorner(gfx::Canvas& c, const Perimeter& edge, const Piece& piece, float head, float beam,
                 const gfx::Color& accent, float alpha) {
    const float a = alpha * edgelight::tailAlpha((head - (piece.s0 + piece.s1) * 0.5f) / beam);
    if (a <= 0.002f) return;
    c.pushClip(edge.cornerBox(piece.segment));
    for (const edgelight::Band& band : edgelight::kBands) {
        if (edge.squareBand(band.inset1)) continue;   // a corner tighter than the band: the edges' bands meet there
        const edgelight::CornerArc arc = edge.arc(piece.segment, (band.inset0 + band.inset1) * 0.5f);
        c.arc(arc.center, arc.radius, arc.startDeg + 90.f * piece.t0, 90.f * (piece.t1 - piece.t0),
              edgelight::beamColor(accent, a * band.alpha), band.inset1 - band.inset0);
    }
    c.popClip();
}

} // namespace

void EdgeLightView::paint(gfx::Canvas& c, ui::Window& window) {
    const player::Player* p = ctx().player;
    edgelight::Inputs in;
    in.enabled = Settings::get().edgeLight;
    // As the seek wave flows: only while it really plays (a song preview holding the player counts as paused).
    in.playing = p && p->status() == player::Status::Playing && !p->previewHoldsCurrent();
    in.shown = window.isShown();
    in.fullscreen = window.isFullscreen();
    in.animations = ui::motion::systemAnimations();
    in.reducedMotion = ui::motion::reduced();
    light_.step(ui::frame::now(), edgelight::decide(in));
    if (!light_.visible() && !light_.animating()) return;

    // The window's real corners ("Köşe yuvarlaklığı" on both platforms: DWM's 0 / 4 / 8 px, GTK's any radius).
    const Perimeter edge(window.clientRect(), window.cornerRadius());
    const float length = edge.length(), beam = edgelight::beamLength(length);
    if (!(beam > 0)) return;
    const float head = static_cast<float>(light_.phase()) * length;
    if (light_.visible()) {
        const gfx::Color accent = gfx::accent().base;   // follows the cover, cross-fading (gfx::Theme::tick)
        const float alpha = edgelight::peakAlpha(gfx::isLightTheme()) * light_.visibility();
        std::pair<float, gfx::Color> stops[std::size(edgelight::kBands)][kStops];
        for (size_t b = 0; b < std::size(edgelight::kBands); ++b) beamStops(stops[b], accent, alpha * edgelight::kBands[b].alpha);
        for (const Piece& piece : edge.pieces(head - beam, head)) {
            if (Perimeter::isCorner(piece.segment)) paintCorner(c, edge, piece, head, beam, accent, alpha);
            else paintEdge(c, edge, piece, head, beam, stops);
        }
    }
    // The next frame repaints where the beam is now and where it may get to (Light::maxStep ahead).
    if (light_.animating())
        for (const gfx::Rect& r : edge.areas(head - beam, head + edgelight::Light::maxStep(length), edgelight::kDepth))
            window.invalidateAfterShown(edgelight::kFrameMs, r);
}

} // namespace st::app
