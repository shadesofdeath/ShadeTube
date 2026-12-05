#pragma once
// Kenar ışığı (the window edge light, docs/DEVELOPMENT.md 3.96): while music plays, a soft beam in the accent colour
// travels round the main window's edge, one lap in kLapMs: a short bright head and a tail that fades out behind it, a
// thin line at the very edge with a faint glow a few DIPs inward. Paused or stopped it fades out; it never shows
// (nothing drawn, no frames) when Ayarlar › Görünüm › "Kenar ışığı" is off, with Hareketi azalt or the system's
// animations off, in full screen, or while the window is hidden or minimized.
//
// The pure part lives here (gfx/Types only; edgelight_test): the edge as a path (a rounded rectangle walked
// clockwise, its corners as round as the window's), the brightness along the beam, the bands it is drawn in, its
// visibility and travel over time, the decision whether it runs, and the areas a frame changes (Linux repaints just
// those, ui::Window::invalidateAfterShown(ms, area)). app/EdgeLightUi draws it; Shell::paint calls that last.
#include "gfx/Types.h"

#include <vector>

namespace st::app::edgelight {

inline constexpr double kLapMs = 24000;    // one lap of the edge at full speed: slow, calm (~175 DIPs a second)
inline constexpr double kFadeMs = 500;     // fading in (playing starts) and out (paused / stopped)
// Its own repaints: ~20 fps (every third 60 Hz refresh; ~9 DIPs a step on a 1280 x 820 window, soft enough to look
// continuous). Frames that come sooner for something else (the seek wave's, 25 ms) move it too, at the same speed.
inline constexpr double kFrameMs = 50;
inline constexpr double kMaxStepMs = 100;  // the most one frame moves it on (a late frame does not make it jump)
inline constexpr double kGapMs = 250;      // longer without a frame (hidden, minimized, covered): no fade, settled at once
inline constexpr float kHeadFrac = 0.08f;  // the share of the beam over which its head rises from 0 to full

// ---- the edge ----------------------------------------------------------------------------------------------------

// The window's edge as a closed path: a rounded rectangle walked clockwise from the top edge's left end (where the
// top-left corner ends). Eight segments: 0 top edge, 1 top-right corner, 2 right edge, 3 bottom-right corner, 4 bottom
// edge, 5 bottom-left corner, 6 left edge, 7 top-left corner. A position `s` is a distance in DIPs along it (any
// value: taken modulo length()). Concentric paths inside it (`inset`: the same corner centres, the radius minus the
// inset) are walked with the same positions: an edge point at `s` lies at the same place along the edge, a corner
// point at the same angle, so the bands of the beam stay side by side.
struct Sample {
    gfx::Point point;     // on the path inset by `inset`
    gfx::Point tangent;   // unit direction of travel
    int segment = 0;      // 0..7
    float t = 0;          // 0..1 within the segment
};

// The part of an interval of the path in one segment.
struct Piece {
    int segment = 0;
    float s0 = 0, s1 = 0;   // where it begins / ends (DIPs along the path, s0 < s1; not wrapped: may pass length())
    float t0 = 0, t1 = 0;   // the same within the segment, 0..1
};

// A corner's arc (on the path inset by `inset`) in ui::Canvas::arc's terms: degrees clockwise from straight up.
struct CornerArc {
    gfx::Point center;
    float radius = 0;
    float startDeg = 0;   // where the corner begins (its sweep is 90)
};

class Perimeter {
public:
    // `radius` is clamped to 0..half the shorter side.
    Perimeter(const gfx::Rect& r, float radius);
    const gfx::Rect& rect() const { return r_; }
    float radius() const { return radius_; }
    float length() const { return length_; }
    static bool isCorner(int segment) { return (segment & 1) != 0; }
    float segmentStart(int segment) const { return start_[segment]; }
    float segmentLength(int segment) const { return len_[segment]; }

    Sample at(float s, float inset = 0) const;
    // The pieces of [from, to] (from <= to; at most one lap), segment by segment in the order of travel.
    std::vector<Piece> pieces(float from, float to) const;
    // A corner segment's arc on the path inset by `inset`, and the square between the window's corner and the arc's
    // centre that holds it (every band of the beam turns there: a clip that cuts the round caps off at the edges).
    CornerArc arc(int segment, float inset) const;
    gfx::Rect cornerBox(int segment) const;
    // A band between `inset0` and `inset1` from the edge turns round the corners as arcs where the corners are at least
    // that round (radius >= inset1); in a tighter corner (a square window, Windows' 4 px) its corners are square: no
    // arc, and the four edges' bands meet as a pinwheel instead, each running from inset0 into the corner it comes from
    // (holding that corner's square) to inset1 before the next one, so they neither overlap nor leave a gap.
    bool squareBand(float inset1) const { return radius_ < inset1; }
    // An edge piece's band between `inset0` and `inset1` from the edge (the rectangle its gradient fills).
    gfx::Rect band(const Piece& piece, float inset0, float inset1) const;
    // What drawing [from, to] covers, `depth` DIPs deep: an edge piece's band, a corner's whole box; neighbours joined
    // where that wastes little (a corner and the edge next to it), so mostly one or two rectangles.
    std::vector<gfx::Rect> areas(float from, float to, float depth) const;

private:
    gfx::Rect plainBand(const Piece& piece, float inset0, float inset1) const;   // the piece's own stretch of the edge
    gfx::Rect r_;
    float radius_ = 0, length_ = 0;
    float start_[8] = {}, len_[8] = {};
};

// ---- the beam ----------------------------------------------------------------------------------------------------

// How long the beam is on an edge `perimeter` DIPs long: 12 % of it, 160..480 DIPs (never more than 40 % of it).
float beamLength(float perimeter);
// Brightness 0..1 at `d` along the beam: 0 = its head .. 1 = the end of its tail. It rises smoothly over the first
// kHeadFrac (no hard tip) to 1, then falls off quadratically to 0 at the end. 0 outside 0..1.
float tailAlpha(float d);

// The bands it is drawn in, from the edge inward: the line (1.75 DIP) and a faint glow in two steps, 5.5 DIPs in all.
struct Band {
    float inset0, inset1;   // DIPs from the edge
    float alpha;            // of the line's
};
inline constexpr Band kBands[] = {{0.f, 1.75f, 1.f}, {1.75f, 3.5f, 0.28f}, {3.5f, 5.5f, 0.09f}};
inline constexpr float kDepth = 5.5f;
// The line's opacity at the head at full visibility: calm, never flashy (the light theme's darker accent a bit more).
float peakAlpha(bool lightTheme);
// The beam's colour at brightness `alpha`: the accent it is given (gfx::accent().base, which already cross-fades over
// 600 ms when the cover changes it, gfx::Theme::tick) with that opacity.
gfx::Color beamColor(const gfx::Color& accent, float alpha);

// ---- when it runs ------------------------------------------------------------------------------------------------

struct Inputs {
    bool enabled = true;         // Ayarlar › Görünüm › "Kenar ışığı" (Settings::edgeLight)
    bool playing = false;        // the player plays (Status::Playing; not paused, stopped, loading, buffering, nor
                                 // held by a song preview)
    bool shown = true;           // the window is visible and not minimized (ui::Window::isShown)
    bool fullscreen = false;     // the window is full screen (ui::Window::isFullscreen: the visualizer)
    bool animations = true;      // the system's animations (ui::motion::systemAnimations)
    bool reducedMotion = false;  // Hareketi azalt (ui::motion::reduced)
};

enum class Mode {
    Off,    // nothing drawn from this frame on, at once (no fade, no frames)
    Rest,   // fade out and stay out (paused / stopped)
    Run,    // fade in and travel
};
Mode decide(const Inputs& in);

// The light over time, stepped once per frame with the frame's time (frame::now()).
class Light {
public:
    // Moves on to `nowMs`. Visibility goes towards 1 (Run) or 0 (Rest) over kFadeMs (Off: 0 at once); the head
    // travels a lap per kLapMs times the visibility, so it eases into motion as it appears and to a stop as it fades.
    // A step covers at most kMaxStepMs; after more than kGapMs without one (no frames: the window was hidden,
    // minimized or covered, or it was idle) nothing moves in it, and a light that should rest is out at once (never
    // seen fading on a window that just came back); one that should run fades in from where it was.
    void step(double nowMs, Mode mode);
    float visibility() const;       // 0..1, eased (smoothstep of the linear fade)
    double phase() const { return phase_; }   // the head's place in laps: 0..1 from the top edge's left end
    bool visible() const { return v_ > 0.f; }
    // It wants the next frame: running, or still fading out.
    bool animating() const { return mode_ == Mode::Run || (mode_ == Mode::Rest && v_ > 0.f); }
    // How far the head may move in one frame (DIPs, on an edge `perimeter` long): the areas a frame asks to repaint
    // reach that far ahead.
    static float maxStep(float perimeter);

private:
    double last_ = -1;
    double phase_ = 0;
    float v_ = 0;   // linear 0..1
    Mode mode_ = Mode::Off;
};

} // namespace st::app::edgelight
