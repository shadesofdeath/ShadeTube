// Developer test for Kenar ışığı, the window edge light (app/EdgeLight; offline, no window, deterministic):
//   1. The edge as a path: lengths, the top edge's left end at 0, every point on the rounded rectangle, unit tangents,
//      continuity everywhere and at the eight seams (point and direction), wrapping, square corners, a clamped radius;
//      the concentric bands (a point inset by m lies m along the inward normal, corners included).
//   2. Pieces of an interval: contiguous, exactly covering it, in the order of travel, across the lap's end; corner arcs
//      in ui::Canvas::arc's terms meet the edges; the corner boxes hold every band's arc; edge bands.
//   3. The areas a frame repaints hold every band of the beam and the step ahead, as one to three thin rectangles.
//      Corners tighter than a band (a square window, Windows' 4 px): that band turns square, the edges' bands meeting
//      as a pinwheel (every point of its ring near each corner covered exactly once, nothing outside it, all of it in
//      the areas).
//   4. The beam: its length, the brightness along its tail (a soft head, falling to 0, continuous), its colour.
//   5. The colour cross-fade: the beam takes gfx::accent(), which fades over 600 ms from the old cover's colour to the
//      new one (gfx::Theme::tick): no jump between 30 fps frames, the new colour at the end.
//   6. When it runs: playing, paused, stopped, minimized, hidden, the system's animations off, reduce motion, full
//      screen, the setting off; the visibility's fades, the travel (a lap in 24 s: where the head is after N ms, in
//      its own 50 ms frames and the seek wave's 25 ms ones; easing in and out), late frames and gaps, and that a frame
//      never moves the head further than the areas reach.
#include "app/EdgeLight.h"
#include "gfx/Theme.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <vector>

using namespace st;
using namespace st::app::edgelight;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

bool approx(float a, float b, float eps = 1e-3f) { return std::abs(a - b) <= eps; }
bool approx(gfx::Point a, gfx::Point b, float eps = 1e-3f) { return approx(a.x, b.x, eps) && approx(a.y, b.y, eps); }
float dist(gfx::Point a, gfx::Point b) { return std::hypot(a.x - b.x, a.y - b.y); }
bool inside(const gfx::Rect& r, gfx::Point p, float eps = 1e-3f) {
    return p.x >= r.x - eps && p.x <= r.right() + eps && p.y >= r.y - eps && p.y <= r.bottom() + eps;
}

// Distance of `p` from the rounded rectangle's outline (0 = on it).
float offOutline(const gfx::Rect& r, float R, gfx::Point p) {
    const float cx = std::clamp(p.x, r.x + R, r.right() - R), cy = std::clamp(p.y, r.y + R, r.bottom() - R);
    const bool inCornerZone = (p.x < r.x + R || p.x > r.right() - R) && (p.y < r.y + R || p.y > r.bottom() - R);
    if (inCornerZone) return std::abs(dist(p, {cx, cy}) - R);
    // On a straight part: the distance to the nearest edge line.
    return std::min({std::abs(p.x - r.x), std::abs(p.x - r.right()), std::abs(p.y - r.y), std::abs(p.y - r.bottom())});
}

// Canvas::arc's point at `deg` (0 = up, clockwise).
gfx::Point arcPoint(const CornerArc& a, float deg) {
    const float rad = (deg - 90.f) * std::numbers::pi_v<float> / 180.f;
    return {a.center.x + a.radius * std::cos(rad), a.center.y + a.radius * std::sin(rad)};
}

void testPath() {
    std::printf("path\n");
    const gfx::Rect r{10, 20, 400, 300};
    const float R = 8;
    const Perimeter p(r, R);
    const float quarter = R * std::numbers::pi_v<float> / 2;
    CHECK(approx(p.length(), 2 * (400 - 16) + 2 * (300 - 16) + 4 * quarter, 1e-2f));
    CHECK(approx(p.segmentLength(0), 384) && approx(p.segmentLength(2), 284) && approx(p.segmentLength(1), quarter));
    CHECK(approx(p.at(0).point, {18, 20}) && approx(p.at(0).tangent, {1, 0}) && p.at(0).segment == 0);
    // Each corner begins where its edge ends and ends where the next edge begins.
    CHECK(approx(p.at(p.segmentStart(1)).point, {402, 20}));
    CHECK(approx(p.at(p.segmentStart(2)).point, {410, 28}) && approx(p.at(p.segmentStart(2)).tangent, {0, 1}));
    CHECK(approx(p.at(p.segmentStart(4)).point, {402, 320}) && approx(p.at(p.segmentStart(4)).tangent, {-1, 0}));
    CHECK(approx(p.at(p.segmentStart(6)).point, {10, 312}) && approx(p.at(p.segmentStart(6)).tangent, {0, -1}));
    // The middle of the top-right corner: 45 degrees round from its centre, heading down-right.
    const Sample mid = p.at(p.segmentStart(1) + quarter / 2);
    const float h = R * std::sqrt(0.5f);
    CHECK(mid.segment == 1 && approx(mid.t, 0.5f) && approx(mid.point, {402 + h, 28 - h}) &&
          approx(mid.tangent, {std::sqrt(0.5f), std::sqrt(0.5f)}));
    // Wrapping.
    CHECK(approx(p.at(p.length()).point, p.at(0).point) && approx(p.at(-1).point, p.at(p.length() - 1).point, 1e-2f));
    CHECK(approx(p.at(3 * p.length() + 5).point, p.at(5).point, 1e-2f));

    // Walked in small steps: always on the outline, unit tangents, no jumps in place or direction.
    bool onOutline = true, unit = true, continuous = true, smooth = true, segOk = true;
    const float step = 0.25f;
    Sample prev = p.at(0);
    for (float s = step; s <= p.length() + 1e-3f; s += step) {
        const Sample cur = p.at(s);
        onOutline = onOutline && offOutline(r, R, cur.point) < 1e-3f;
        unit = unit && approx(std::hypot(cur.tangent.x, cur.tangent.y), 1.f, 1e-4f);
        continuous = continuous && dist(cur.point, prev.point) <= step * 1.001f + 1e-4f;
        // Turning at most what a quarter circle of radius R turns over `step`.
        const float dot = cur.tangent.x * prev.tangent.x + cur.tangent.y * prev.tangent.y;
        smooth = smooth && dot >= std::cos(step / R) - 1e-4f;
        segOk = segOk && (cur.segment == prev.segment || cur.segment == (prev.segment + 1) % 8);
        prev = cur;
    }
    CHECK(onOutline);
    CHECK(unit);
    CHECK(continuous);
    CHECK(smooth);
    CHECK(segOk);
    // Right at the seams (within a thousandth of a DIP on either side).
    bool seams = true;
    for (int i = 0; i < 8; ++i) {
        const float s = p.segmentStart(i);
        const Sample a = p.at(s - 1e-3f), b = p.at(s + 1e-3f);
        seams = seams && dist(a.point, b.point) < 1e-2f && approx(a.tangent, b.tangent, 1e-2f);
    }
    CHECK(seams);

    // Concentric bands: a point inset by m is m along the inward normal (-tangent.y, tangent.x), on edges and corners.
    bool bands = true;
    for (float s = 0; s < p.length(); s += 1.7f) {
        const Sample o = p.at(s);
        for (const float m : {1.75f, 3.5f, 5.5f}) {
            const Sample in = p.at(s, m);
            bands = bands && approx(in.point, {o.point.x - m * o.tangent.y, o.point.y + m * o.tangent.x}, 2e-3f) &&
                    approx(in.tangent, o.tangent, 1e-4f);
        }
    }
    CHECK(bands);

    // Square corners (radius 0): the corners are empty, the path is the rectangle's outline.
    const Perimeter sq(r, 0);
    CHECK(approx(sq.length(), 2 * (400 + 300)) && approx(sq.segmentLength(1), 0));
    bool sqOk = true;
    for (float s = 0; s < sq.length(); s += 0.5f) {
        const Sample a = sq.at(s);
        sqOk = sqOk && !Perimeter::isCorner(a.segment) && offOutline(r, 0, a.point) < 1e-3f;
    }
    CHECK(sqOk);
    CHECK(approx(sq.at(400).point, {410, 20}) && approx(sq.at(400).tangent, {0, 1}));
    // A radius larger than the shorter side allows is clamped to half of it.
    CHECK(approx(Perimeter({0, 0, 100, 60}, 1000).radius(), 30));
    CHECK(approx(Perimeter({0, 0, 100, 60}, -4).radius(), 0));
}

void testPieces() {
    std::printf("pieces\n");
    const gfx::Rect r{0, 0, 1440, 900};
    const Perimeter p(r, 8);
    const float L = p.length();
    // Contiguous, covering [from, to] exactly, in the order of travel.
    bool covers = true, order = true, fractions = true;
    for (const float from : {-300.f, 0.f, 100.f, 1430.f, L - 20, 2 * L + 7}) {
        for (const float len : {5.f, 60.f, 480.f, 1000.f, L}) {
            const auto ps = p.pieces(from, from + len);
            float sum = 0, at = from;
            for (size_t i = 0; i < ps.size(); ++i) {
                covers = covers && approx(ps[i].s0, at, 1e-2f) && ps[i].s1 > ps[i].s0;
                sum += ps[i].s1 - ps[i].s0;
                at = ps[i].s1;
                if (i > 0) order = order && ps[i].segment == (ps[i - 1].segment + 1) % 8;
                fractions = fractions && ps[i].t0 >= -1e-4f && ps[i].t1 <= 1 + 1e-4f && ps[i].t0 < ps[i].t1;
                // The piece's ends are where the path is at s0 / s1.
                fractions = fractions && approx(p.at(ps[i].s0).point,
                                              p.at(p.segmentStart(ps[i].segment) + ps[i].t0 * p.segmentLength(ps[i].segment)).point, 1e-2f);
            }
            covers = covers && approx(sum, len, 2e-2f) && approx(at, from + len, 2e-2f);
        }
    }
    CHECK(covers);
    CHECK(order);
    CHECK(fractions);
    // Across the lap's end: the left edge, the top-left corner, then the top edge.
    const auto wrap = p.pieces(-40, 30);
    CHECK(wrap.size() == 3 && wrap[0].segment == 6 && wrap[1].segment == 7 && wrap[2].segment == 0);
    CHECK(p.pieces(10, 10).empty() && p.pieces(10, 5).empty());
    CHECK(p.pieces(0, 3 * L).size() == 8);   // at most one lap

    // Corners in Canvas::arc's terms: the arc starts where the edge before it ends and sweeps 90 degrees clockwise to
    // where the next edge begins, for every band.
    bool arcs = true;
    for (int seg = 1; seg < 8; seg += 2) {
        for (const float m : {0.875f, 2.625f, 4.5f}) {
            const CornerArc a = p.arc(seg, m);
            arcs = arcs && approx(a.radius, 8 - m) &&
                   approx(arcPoint(a, a.startDeg), p.at(p.segmentStart(seg), m).point, 2e-3f) &&
                   approx(arcPoint(a, a.startDeg + 90), p.at(p.segmentStart((seg + 1) % 8), m).point, 2e-3f) &&
                   approx(arcPoint(a, a.startDeg + 45), p.at(p.segmentStart(seg) + p.segmentLength(seg) / 2, m).point, 2e-3f);
            // The corner box holds the band's arc (its stroke included).
            const gfx::Rect box = p.cornerBox(seg);
            for (float d = 0; d <= 90; d += 5) {
                const gfx::Point c = arcPoint(a, a.startDeg + d);
                arcs = arcs && inside(box, c);
            }
        }
    }
    CHECK(arcs);
    // The boxes sit in the window's corners, radius x radius.
    CHECK(approx(p.cornerBox(1).x, 1432) && approx(p.cornerBox(1).y, 0) && approx(p.cornerBox(5).x, 0) &&
          approx(p.cornerBox(5).y, 892) && approx(p.cornerBox(3).w, 8));
    // An edge piece's band: along the piece, between the two insets.
    const Piece top{0, 100, 300, 0, 0};
    const gfx::Rect b = p.band(top, 1.75f, 3.5f);
    CHECK(approx(b.x, 108) && approx(b.y, 1.75f) && approx(b.w, 200) && approx(b.h, 1.75f));
    const Piece right{2, p.segmentStart(2) + 10, p.segmentStart(2) + 50, 0, 0};
    const gfx::Rect rb = p.band(right, 0, 5.5f);
    CHECK(approx(rb.x, 1440 - 5.5f) && approx(rb.y, 18) && approx(rb.w, 5.5f) && approx(rb.h, 40));
    const Piece bottom{4, p.segmentStart(4) + 10, p.segmentStart(4) + 50, 0, 0};
    const gfx::Rect bb = p.band(bottom, 0, 1.75f);
    CHECK(approx(bb.x, 1432 - 50) && approx(bb.y, 900 - 1.75f) && approx(bb.w, 40));
}

void testAreas() {
    std::printf("areas\n");
    const gfx::Rect r{0, 0, 1440, 900};
    const Perimeter p(r, 8);
    const float L = p.length(), beam = beamLength(L), ahead = Light::maxStep(L);
    bool hold = true, few = true, thin = true;
    int most = 0;
    for (float head = 0; head < L; head += 13.7f) {
        const auto rects = p.areas(head - beam, head + ahead, kDepth);
        most = std::max(most, static_cast<int>(rects.size()));
        few = few && !rects.empty() && rects.size() <= 3;
        float total = 0;
        for (const auto& a : rects) total += a.w * a.h;
        thin = thin && total < 0.02f * r.w * r.h;
        // Every band point of the beam now and of the next frame's (up to `ahead` further) is in one of them.
        for (float s = head - beam; s <= head + ahead; s += 3.1f) {
            for (const float m : {0.f, 0.875f, 1.75f, 3.5f, 5.5f}) {
                const gfx::Point q = p.at(s, m).point;
                hold = hold && std::any_of(rects.begin(), rects.end(), [&](const gfx::Rect& a) { return inside(a, q); });
            }
        }
    }
    CHECK(hold);
    CHECK(few);
    CHECK(thin);
    std::printf("  (at most %d rectangles a frame)\n", most);
    // A corner and the edge next to it are one rectangle; two edges across a corner stay apart.
    const auto corner = p.areas(p.segmentStart(1) - 100, p.segmentStart(1) + 4, kDepth);
    CHECK(corner.size() == 1 && approx(corner[0].y, 0) && corner[0].h <= 8.01f);
    const auto across = p.areas(p.segmentStart(1) - 100, p.segmentStart(2) + 100, kDepth);
    CHECK(across.size() == 2);
}

// Corners tighter than the beam's bands ("Köşe yuvarlaklığı" 0: a square window; Windows' small 4 px): the bands that
// do not fit turn square, the edges' bands meeting as a pinwheel.
void testSquareCorners() {
    std::printf("square corners\n");
    const gfx::Rect r{0, 0, 1440, 900};
    const auto contains = [](const gfx::Rect& a, float x, float y) {   // half-open: a shared side counts once
        return x >= a.x && x < a.right() && y >= a.y && y < a.bottom();
    };
    for (const float R : {0.f, 4.f}) {
        const Perimeter p(r, R);
        // Which bands are square: those deeper than the corner is round.
        bool which = true;
        for (const Band& b : kBands) which = which && p.squareBand(b.inset1) == (R < b.inset1);
        CHECK(which);
        bool exactlyOnce = true, held = true;
        for (int k = 0; k < 4; ++k) {
            // A beam round corner k: the edge before it, the corner, the edge after it.
            const int corner = 2 * k + 1;
            const float from = p.segmentStart(corner) - 60, to = p.segmentStart((corner + 1) % 8) + 60 +
                                                               (corner == 7 ? p.length() : 0.f);
            const auto pieces = p.pieces(from, to);
            const auto areas = p.areas(from, to, kDepth);
            for (const Band& b : kBands) {
                if (!p.squareBand(b.inset1)) continue;
                std::vector<gfx::Rect> rects;
                for (const Piece& piece : pieces)
                    if (!Perimeter::isCorner(piece.segment))
                        if (const gfx::Rect br = p.band(piece, b.inset0, b.inset1); !br.empty()) rects.push_back(br);
                // Within 12 DIPs of the corner: every point of the band's square ring is covered exactly once,
                // nothing outside it at all.
                const float cx = k == 0 || k == 1 ? r.right() - 12 : r.x, cy = k == 1 || k == 2 ? r.bottom() - 12 : r.y;
                for (float x = cx + 0.125f; x < cx + 12; x += 0.25f) {
                    for (float y = cy + 0.125f; y < cy + 12; y += 0.25f) {
                        const float inset = std::min({x - r.x, r.right() - x, y - r.y, r.bottom() - y});
                        const bool ring = inset >= b.inset0 && inset < b.inset1;
                        const auto n = std::count_if(rects.begin(), rects.end(),
                                                     [&](const gfx::Rect& a) { return contains(a, x, y); });
                        exactlyOnce = exactlyOnce && (ring ? n == 1 : n == 0);
                        if (n > 0)
                            held = held && std::any_of(areas.begin(), areas.end(), [&](const gfx::Rect& a) {
                                       return inside(a, {x, y});
                                   });
                    }
                }
            }
        }
        CHECK(exactlyOnce);
        CHECK(held);
    }
    // Square: no arcs at all (zero-long corners); 4 px: the line and the first glow still turn as arcs.
    const Perimeter sq(r, 0), small4(r, 4);
    CHECK(sq.squareBand(kBands[0].inset1) && !small4.squareBand(kBands[0].inset1) &&
          !small4.squareBand(kBands[1].inset1) && small4.squareBand(kBands[2].inset1));
    // The top edge's band from the top-left corner to the top-right one: from inset0 in to inset1 before the end.
    const Piece top{0, 0, sq.segmentLength(0), 0, 1};
    const gfx::Rect tb = sq.band(top, 1.75f, 3.5f);
    CHECK(approx(tb.x, 1.75f) && approx(tb.right(), 1440 - 3.5f) && approx(tb.y, 1.75f) && approx(tb.h, 1.75f));
    // The right edge's, starting round a 4 px corner: back to inset0 from the top (into the corner's square).
    const Piece right{2, small4.segmentStart(2), small4.segmentStart(2) + 50, 0, 50 / small4.segmentLength(2)};
    const gfx::Rect rb = small4.band(right, 3.5f, 5.5f);
    CHECK(approx(rb.y, 3.5f) && approx(rb.bottom(), 54) && approx(rb.x, 1440 - 5.5f) && approx(rb.w, 2));
}

void testBeam() {
    std::printf("beam\n");
    CHECK(approx(beamLength(4000), 480) && approx(beamLength(2000), 240) && approx(beamLength(1000), 160) &&
          approx(beamLength(300), 120) && beamLength(0) == 0);
    // The tail: 0 at the very tip, a smooth rise to 1 at kHeadFrac, then down to 0 at the end; nothing outside.
    CHECK(tailAlpha(0) == 0 && approx(tailAlpha(kHeadFrac), 1) && approx(tailAlpha(1), 0) && tailAlpha(-0.01f) == 0 &&
          tailAlpha(1.01f) == 0);
    bool rises = true, falls = true, continuous = true;
    float prev = tailAlpha(0);
    for (int i = 1; i <= 1000; ++i) {
        const float d = i / 1000.f, a = tailAlpha(d);
        if (d <= kHeadFrac) rises = rises && a >= prev;
        else falls = falls && a <= prev;
        continuous = continuous && std::abs(a - prev) < 0.025f;
        prev = a;
    }
    CHECK(rises);
    CHECK(falls);
    CHECK(continuous);
    CHECK(approx(tailAlpha(0.5f), std::pow(1 - (0.5f - kHeadFrac) / (1 - kHeadFrac), 2.f)));
    // Bands from the edge inward, touching, fading; calm opacities.
    bool bandsOk = approx(kBands[0].inset0, 0) && approx(kBands[std::size(kBands) - 1].inset1, kDepth);
    for (size_t i = 1; i < std::size(kBands); ++i)
        bandsOk = bandsOk && approx(kBands[i].inset0, kBands[i - 1].inset1) && kBands[i].alpha < kBands[i - 1].alpha;
    CHECK(bandsOk);
    CHECK(kBands[0].inset1 >= 1.5f && kBands[0].inset1 <= 2.f && kDepth <= 6.f);
    CHECK(peakAlpha(false) <= 0.6f && peakAlpha(true) <= 0.65f);
    // The colour: the accent's channels, the opacity asked for (clamped).
    const gfx::Color acc = gfx::Color::rgb(0x5BC0EB);
    const gfx::Color c = beamColor(acc, 0.3f);
    CHECK(c.r == acc.r && c.g == acc.g && c.b == acc.b && approx(c.a, 0.3f));
    CHECK(approx(beamColor(acc, 2).a, 1) && approx(beamColor(acc, -1).a, 0));
}

void testColorFade() {
    std::printf("color cross-fade\n");
    auto& theme = gfx::Theme::get();
    theme.setAccent(gfx::Color::rgb(0xE8505B), false);   // the old cover's colour, at once
    const gfx::Color from = theme.accent().base;
    theme.setAccent(gfx::Color::rgb(0x3FA7D6));          // a song change: the new cover's
    const gfx::Color to = theme.accentTarget();
    CHECK(!(from == to));
    CHECK(theme.accent().base == from);                  // nothing jumps before the first frame
    // 30 fps frames over the fade: each frame moves a little, always towards the new colour, never past it. The
    // theme's easing (1 - (1 - t)^4) moves most at the start: a fifth of the way in the first frame, then less.
    double t = 10'000;
    theme.tick(t);   // stamps the fade's start
    bool monotonic = true, gentle = true, between = true;
    float lastK = 0, firstStep = -1;
    int frames = 0;
    while (theme.tick(t += 33.3)) {
        const gfx::Color c = beamColor(theme.accent().base, 0.5f);
        const float k = (c.b - from.b) / (to.b - from.b);   // progress on the blue channel
        monotonic = monotonic && k >= lastK - 1e-5f;
        gentle = gentle && k - lastK < 0.25f;
        if (firstStep < 0) firstStep = k;
        between = between && k > 0 && k <= 1.0001f && approx(c.a, 0.5f);
        if (!(k > 0 && k <= 1.0001f && approx(c.a, 0.5f)))
            std::printf("  frame %d: k %.6f alpha %.4f\n", frames, k, c.a);
        lastK = k;
        ++frames;
    }
    std::printf("  first frame %.3f of the way, %d frames\n", firstStep, frames);
    CHECK(monotonic);
    CHECK(gentle);
    CHECK(between);
    CHECK(frames >= 15 && frames <= 19);                 // ~600 ms of frames
    CHECK(approx(static_cast<float>(t - 10'000), 600, 40));
    CHECK(theme.accent().base == to && beamColor(theme.accent().base, 1).b == to.b);
}

void testDecision() {
    std::printf("decision\n");
    Inputs playing;
    playing.playing = true;
    CHECK(decide(playing) == Mode::Run);
    Inputs paused = playing;
    paused.playing = false;   // paused, stopped, loading, buffering, a song preview holding it
    CHECK(decide(paused) == Mode::Rest);
    for (int k = 0; k < 6; ++k) {
        Inputs in = playing;
        switch (k) {
        case 0: in.enabled = false; break;        // "Kenar ışığı" off
        case 1: in.shown = false; break;          // minimized / hidden in the tray
        case 2: in.fullscreen = true; break;      // full screen (the visualizer)
        case 3: in.animations = false; break;     // the system's animations off
        case 4: in.reducedMotion = true; break;   // Hareketi azalt
        default: in.shown = false, in.playing = false; break;
        }
        CHECK(decide(in) == Mode::Off);
    }
}

void testLight() {
    std::printf("light\n");
    const double kFrame = kFrameMs;   // its own frames (50 ms); faster ones (the seek wave's) move it the same
    const int kFadeFrames = static_cast<int>(kFadeMs / kFrame);
    CHECK(kLapMs == 24'000 && kFrameMs == 50 && kFadeFrames == 10);
    // Off: nothing at all.
    {
        Light l;
        l.step(1000, Mode::Off);
        CHECK(!l.visible() && !l.animating());
    }
    // Paused from the start: nothing drawn, no frames asked for.
    {
        Light l;
        l.step(1000, Mode::Rest);
        l.step(1025, Mode::Rest);
        CHECK(!l.visible() && !l.animating() && l.phase() == 0);
    }
    // Playing starts (after an idle while without frames): it fades in over kFadeMs and eases into motion.
    Light l;
    l.step(0, Mode::Rest);
    double t = 60'000;
    l.step(t, Mode::Run);                               // a gap: nothing moves in this step
    CHECK(l.visibility() == 0 && l.phase() == 0 && l.animating());
    double lastPhase = 0, lastStep = 0;
    bool easesIn = true;
    for (int i = 0; i < kFadeFrames; ++i) {             // 500 ms
        l.step(t += kFrame, Mode::Run);
        const double moved = l.phase() - lastPhase;
        easesIn = easesIn && moved >= lastStep - 1e-12;
        lastStep = moved;
        lastPhase = l.phase();
        if (i == kFadeFrames / 2 - 1) CHECK(l.visibility() > 0.3f && l.visibility() < 0.7f);
    }
    CHECK(easesIn);
    CHECK(approx(l.visibility(), 1));
    // Full speed: a lap in kLapMs, 24 s. Where the head is after N ms, in its own 50 ms frames and in the seek wave's
    // 25 ms ones alike: 6 s is a quarter lap (a 1280 x 820 window's ~4 200 DIP edge: ~175 DIPs a second, ~9 a frame).
    const auto lapsMoved = [&](double from) { return std::fmod(l.phase() - from + 1.0, 1.0); };
    double p0 = l.phase();
    for (int i = 0; i < 120; ++i) l.step(t += kFrame, Mode::Run);   // 6 000 ms
    CHECK(std::abs(lapsMoved(p0) - 0.25) < 1e-6);
    p0 = l.phase();
    for (int i = 0; i < 80; ++i) l.step(t += 25, Mode::Run);        // 2 000 ms in 25 ms frames
    CHECK(std::abs(lapsMoved(p0) - 2000.0 / 24'000) < 1e-6);
    p0 = l.phase();
    for (int i = 0; i < 480; ++i) l.step(t += kFrame, Mode::Run);   // 24 000 ms: a whole lap, back where it was
    CHECK(lapsMoved(p0) < 1e-6 || lapsMoved(p0) > 1 - 1e-6);
    // A late frame moves it at most kMaxStepMs on; a gap (window hidden / covered) not at all, and it keeps shining.
    double before = l.phase();
    l.step(t += 180, Mode::Run);
    CHECK(std::abs(std::fmod(l.phase() - before + 1.0, 1.0) - kMaxStepMs / kLapMs) < 1e-9);
    before = l.phase();
    l.step(t += 5000, Mode::Run);
    CHECK(l.phase() == before && approx(l.visibility(), 1));
    // Paused: it fades out over kFadeMs, slowing to a stop, asking for frames until it is gone.
    bool fading = true, slowing = true;
    lastStep = 1;
    lastPhase = l.phase();
    int frames = 0;
    while (l.animating() && frames < 100) {
        l.step(t += kFrame, Mode::Rest);
        const double moved = std::fmod(l.phase() - lastPhase + 1.0, 1.0);
        slowing = slowing && moved <= lastStep + 1e-12;
        lastStep = moved;
        lastPhase = l.phase();
        fading = fading && (l.visible() || !l.animating());
        ++frames;
    }
    CHECK(fading && slowing);
    CHECK(frames == kFadeFrames && !l.visible() && !l.animating());   // 500 ms of 50 ms frames
    // Resting: nothing more; the head stays where it stopped (it goes on from there).
    const double rest = l.phase();
    l.step(t += kFrame, Mode::Rest);
    CHECK(!l.visible() && !l.animating() && l.phase() == rest);
    // Paused while the window was hidden: when it shows again, the light is out at once (no fade on a fresh window).
    l.step(t += kFrame, Mode::Run);
    for (int i = 0; i < 30; ++i) l.step(t += kFrame, Mode::Run);
    CHECK(approx(l.visibility(), 1));
    l.step(t += 10'000, Mode::Rest);
    CHECK(!l.visible() && !l.animating());
    // Switched off (setting, animations, full screen, minimized) while shining: gone in the same frame.
    for (int i = 0; i < 30; ++i) l.step(t += kFrame, Mode::Run);
    CHECK(l.visible());
    l.step(t += kFrame, Mode::Off);
    CHECK(!l.visible() && !l.animating());

    // No frame moves the head further than the areas a frame asks for reach (Light::maxStep), whatever the timing.
    const Perimeter edge({0, 0, 1440, 900}, 8);
    Light m;
    double tm = 0;
    m.step(tm, Mode::Run);
    bool bounded = true;
    unsigned seed = 7;
    for (int i = 0; i < 2000; ++i) {
        seed = seed * 1103515245u + 12345u;
        const double dt = 1 + (seed >> 16) % 300;   // 1..300 ms
        const double was = m.phase();
        m.step(tm += dt, Mode::Run);
        const float moved = static_cast<float>(std::fmod(m.phase() - was + 1.0, 1.0)) * edge.length();
        bounded = bounded && moved <= Light::maxStep(edge.length()) + 1e-3f;
    }
    CHECK(bounded);
    // The "should it draw / animate" table, through decide() and the light.
    struct Case {
        const char* what;
        Inputs in;
        bool drawn, animating;
    };
    Inputs base;
    base.playing = true;
    auto with = [&](auto f) {
        Inputs in = base;
        f(in);
        return in;
    };
    const Case cases[] = {
        {"playing", base, true, true},
        {"paused", with([](Inputs& i) { i.playing = false; }), false, false},
        {"minimized", with([](Inputs& i) { i.shown = false; }), false, false},
        {"hidden in the tray", with([](Inputs& i) { i.shown = false; }), false, false},
        {"animations off", with([](Inputs& i) { i.animations = false; }), false, false},
        {"reduce motion", with([](Inputs& i) { i.reducedMotion = true; }), false, false},
        {"full screen", with([](Inputs& i) { i.fullscreen = true; }), false, false},
        {"setting off", with([](Inputs& i) { i.enabled = false; }), false, false},
    };
    for (const Case& c : cases) {
        Light k;
        double tk = 0;
        for (int i = 0; i < 40; ++i) k.step(tk += kFrame, Mode::Run);   // shining
        for (int i = 0; i < 40; ++i) k.step(tk += kFrame, decide(c.in));   // a second later
        const bool ok = k.visible() == c.drawn && k.animating() == c.animating;
        std::printf("  %-4s  %s\n", ok ? "ok" : "FAIL", c.what);
        if (!ok) ++g_failures;
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testPath();
    testPieces();
    testAreas();
    testSquareCorners();
    testBeam();
    testColorFade();
    testDecision();
    testLight();
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
