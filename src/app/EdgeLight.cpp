#include "app/EdgeLight.h"

// Kenar ışığı: the edge as a path, the beam, when it runs (see EdgeLight.h). Standalone: gfx/Types only.

#include <algorithm>
#include <cmath>
#include <numbers>

namespace st::app::edgelight {

namespace {

constexpr float kHalfPi = std::numbers::pi_v<float> * 0.5f;

float area(const gfx::Rect& r) { return std::max(0.f, r.w) * std::max(0.f, r.h); }

gfx::Rect unite(const gfx::Rect& a, const gfx::Rect& b) {
    const float l = std::min(a.x, b.x), t = std::min(a.y, b.y);
    return {l, t, std::max(a.right(), b.right()) - l, std::max(a.bottom(), b.bottom()) - t};
}

} // namespace

// ---- the edge ----------------------------------------------------------------------------------------------------

Perimeter::Perimeter(const gfx::Rect& r, float radius) : r_(r) {
    r_.w = std::max(0.f, r.w);
    r_.h = std::max(0.f, r.h);
    radius_ = std::clamp(radius, 0.f, std::min(r_.w, r_.h) * 0.5f);
    const float sx = r_.w - 2 * radius_, sy = r_.h - 2 * radius_, quarter = radius_ * kHalfPi;
    const float lens[8] = {sx, quarter, sy, quarter, sx, quarter, sy, quarter};
    float at = 0;
    for (int i = 0; i < 8; ++i) {
        start_[i] = at;
        len_[i] = lens[i];
        at += lens[i];
    }
    length_ = at;
}

Sample Perimeter::at(float s, float inset) const {
    Sample out;
    out.tangent = {1, 0};
    if (!(length_ > 0)) {
        out.point = {r_.x, r_.y};
        return out;
    }
    float m = std::fmod(s, length_);
    if (m < 0) m += length_;
    int i = 0;
    while (i < 7 && !(m < start_[i] + len_[i])) ++i;   // empty segments (square corners) are passed over
    const float t = len_[i] > 0 ? std::clamp((m - start_[i]) / len_[i], 0.f, 1.f) : 0.f;
    out.segment = i;
    out.t = t;
    const float R = radius_, L = r_.x, T = r_.y, Rt = r_.right(), B = r_.bottom();
    const float sx = r_.w - 2 * R, sy = r_.h - 2 * R;
    switch (i) {
    case 0: out.point = {L + R + t * sx, T + inset}; out.tangent = {1, 0}; return out;
    case 2: out.point = {Rt - inset, T + R + t * sy}; out.tangent = {0, 1}; return out;
    case 4: out.point = {Rt - R - t * sx, B - inset}; out.tangent = {-1, 0}; return out;
    case 6: out.point = {L + inset, B - R - t * sy}; out.tangent = {0, -1}; return out;
    default: break;
    }
    const CornerArc a = arc(i, inset);
    // Clockwise on screen (y down) from the corner's start: up, right, down, left for the four corners.
    const float phi = (a.startDeg - 90.f) * std::numbers::pi_v<float> / 180.f + t * kHalfPi;
    out.point = {a.center.x + a.radius * std::cos(phi), a.center.y + a.radius * std::sin(phi)};
    out.tangent = {-std::sin(phi), std::cos(phi)};
    return out;
}

std::vector<Piece> Perimeter::pieces(float from, float to) const {
    std::vector<Piece> out;
    if (!(length_ > 0) || !(to > from)) return out;
    to = std::min(to, from + length_);
    float base = std::floor(from / length_) * length_;   // the lap `from` is in
    int i = 0;
    while (i < 7 && !(from - base < start_[i] + len_[i])) ++i;
    for (int guard = 0; guard < 18; ++guard) {
        const float s0 = base + start_[i], s1 = s0 + len_[i];
        const float a = std::max(from, s0), b = std::min(to, s1);
        if (b > a && len_[i] > 0) out.push_back({i, a, b, (a - s0) / len_[i], (b - s0) / len_[i]});
        if (s1 >= to) break;
        if (++i == 8) {
            i = 0;
            base += length_;
        }
    }
    return out;
}

CornerArc Perimeter::arc(int segment, float inset) const {
    const int k = std::clamp((segment - 1) / 2, 0, 3);   // 0 top-right, 1 bottom-right, 2 bottom-left, 3 top-left
    const float R = radius_;
    const gfx::Point centers[4] = {{r_.right() - R, r_.y + R},
                                   {r_.right() - R, r_.bottom() - R},
                                   {r_.x + R, r_.bottom() - R},
                                   {r_.x + R, r_.y + R}};
    return {centers[k], std::max(0.f, R - inset), 90.f * static_cast<float>(k)};
}

gfx::Rect Perimeter::cornerBox(int segment) const {
    const int k = std::clamp((segment - 1) / 2, 0, 3);
    const float R = radius_;
    switch (k) {
    case 0: return {r_.right() - R, r_.y, R, R};
    case 1: return {r_.right() - R, r_.bottom() - R, R, R};
    case 2: return {r_.x, r_.bottom() - R, R, R};
    default: return {r_.x, r_.y, R, R};
    }
}

gfx::Rect Perimeter::plainBand(const Piece& piece, float inset0, float inset1) const {
    const gfx::Point a = at(piece.s0).point, b = at(piece.s1).point;
    // A piece that ends where its segment ends comes back from at() as the next segment's start: the same point.
    const float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x), y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
    const float d = inset1 - inset0;
    switch (piece.segment) {
    case 0: return {x0, r_.y + inset0, x1 - x0, d};
    case 2: return {r_.right() - inset1, y0, d, y1 - y0};
    case 4: return {x0, r_.bottom() - inset1, x1 - x0, d};
    case 6: return {r_.x + inset0, y0, d, y1 - y0};
    default: return {};
    }
}

gfx::Rect Perimeter::band(const Piece& piece, float inset0, float inset1) const {
    gfx::Rect r = plainBand(piece, inset0, inset1);
    if (!squareBand(inset1) || r.empty()) return r;
    // Square: the pinwheel. Along its edge the band runs from inset0 into the corner it comes from (that corner's
    // square is its own, also where the piece starts at the edge's start, round a corner tighter than inset0) to
    // inset1 before the next corner (whose square the next edge's band holds).
    const bool fromStart = piece.t0 <= 1e-4f;
    const float L = r_.x, T = r_.y, Rt = r_.right(), B = r_.bottom();
    float lo = 0, hi = 0;
    switch (piece.segment) {
    case 0:   // left to right
        lo = fromStart ? L + inset0 : std::max(r.x, L + inset0);
        hi = std::min(r.right(), Rt - inset1);
        return hi > lo ? gfx::Rect{lo, r.y, hi - lo, r.h} : gfx::Rect{};
    case 2:   // top to bottom
        lo = fromStart ? T + inset0 : std::max(r.y, T + inset0);
        hi = std::min(r.bottom(), B - inset1);
        return hi > lo ? gfx::Rect{r.x, lo, r.w, hi - lo} : gfx::Rect{};
    case 4:   // right to left
        hi = fromStart ? Rt - inset0 : std::min(r.right(), Rt - inset0);
        lo = std::max(r.x, L + inset1);
        return hi > lo ? gfx::Rect{lo, r.y, hi - lo, r.h} : gfx::Rect{};
    default:   // 6: bottom to top
        hi = fromStart ? B - inset0 : std::min(r.bottom(), B - inset0);
        lo = std::max(r.y, T + inset1);
        return hi > lo ? gfx::Rect{r.x, lo, r.w, hi - lo} : gfx::Rect{};
    }
}

std::vector<gfx::Rect> Perimeter::areas(float from, float to, float depth) const {
    std::vector<gfx::Rect> out;
    for (const Piece& p : pieces(from, to)) {
        gfx::Rect r;
        if (isCorner(p.segment)) {
            // The whole box (at least `depth` deep: a corner tighter than the beam's bands still holds them).
            const gfx::Rect box = cornerBox(p.segment);
            const float g = std::max(0.f, depth - radius_);
            const int k = (p.segment - 1) / 2;
            r = {box.x - (k == 2 || k == 3 ? 0.f : g), box.y - (k == 1 || k == 2 ? g : 0.f), box.w + g, box.h + g};
        } else {
            // Every band's rectangle (square ones end sooner but may start back in the corner they come from).
            r = plainBand(p, 0, depth);
            if (squareBand(depth) && p.t0 <= 1e-4f && !r.empty()) {
                switch (p.segment) {
                case 0: r = {r_.x, r.y, r.right() - r_.x, r.h}; break;
                case 2: r = {r.x, r_.y, r.w, r.bottom() - r_.y}; break;
                case 4: r = {r.x, r.y, r_.right() - r.x, r.h}; break;
                default: r = {r.x, r.y, r.w, r_.bottom() - r.y}; break;
                }
            }
        }
        if (r.empty()) continue;
        // Joined with the piece before when their bounding box is not much more than the two (a corner and the edge
        // next to it); an edge across a corner from the last one stays apart (their box would be most of the window).
        if (!out.empty()) {
            const gfx::Rect u = unite(out.back(), r);
            if (area(u) <= 1.6f * (area(out.back()) + area(r))) {
                out.back() = u;
                continue;
            }
        }
        out.push_back(r);
    }
    return out;
}

// ---- the beam ----------------------------------------------------------------------------------------------------

float beamLength(float perimeter) {
    if (!(perimeter > 0)) return 0;
    return std::min(std::clamp(perimeter * 0.12f, 160.f, 480.f), perimeter * 0.4f);
}

float tailAlpha(float d) {
    if (!(d >= 0.f) || d > 1.f) return 0.f;
    if (d < kHeadFrac) {
        const float x = d / kHeadFrac;
        return x * x * (3 - 2 * x);
    }
    const float x = (d - kHeadFrac) / (1 - kHeadFrac);
    return (1 - x) * (1 - x);
}

float peakAlpha(bool lightTheme) { return lightTheme ? 0.6f : 0.55f; }

gfx::Color beamColor(const gfx::Color& accent, float alpha) {
    return accent.withAlpha(std::clamp(alpha, 0.f, 1.f) * accent.a);
}

// ---- when it runs ------------------------------------------------------------------------------------------------

Mode decide(const Inputs& in) {
    if (!in.enabled || !in.shown || in.fullscreen || !in.animations || in.reducedMotion) return Mode::Off;
    return in.playing ? Mode::Run : Mode::Rest;
}

void Light::step(double nowMs, Mode mode) {
    // The first step, or one after a gap (no frames while the window was hidden, minimized or covered): nothing moves
    // in it. A light that should be out is out at once (never seen fading on a window that just came back); one that
    // should run fades in from where it was.
    const bool gap = last_ < 0 || nowMs - last_ > kGapMs;
    const double dt = gap ? 0.0 : std::clamp(nowMs - last_, 0.0, kMaxStepMs);
    last_ = nowMs;
    mode_ = mode;
    if (mode == Mode::Off || (mode == Mode::Rest && gap)) {
        v_ = 0;
    } else {
        const float target = mode == Mode::Run ? 1.f : 0.f;
        const float dv = static_cast<float>(dt / kFadeMs);
        v_ = target > v_ ? std::min(target, v_ + dv) : std::max(target, v_ - dv);
    }
    phase_ = std::fmod(phase_ + dt / kLapMs * visibility(), 1.0);
}

float Light::visibility() const {
    const float x = std::clamp(v_, 0.f, 1.f);
    return x * x * (3 - 2 * x);
}

float Light::maxStep(float perimeter) { return static_cast<float>(perimeter * kMaxStepMs / kLapMs); }

} // namespace st::app::edgelight
