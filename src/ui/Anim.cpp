#include "ui/Anim.h"

#include "ui/Platform.h"

#include <atomic>
#include <algorithm>
#include <cmath>
#ifndef _WIN32
#include <chrono>
#endif

namespace st::ui {

namespace {
double g_now = 0, g_begunAt = 0;
bool g_request = false;
int g_local = 0;              // frame::LocalScope depth
bool g_localRequest = false;  // a frame asked for inside one
int g_interval = 0;   // the smallest sync interval asked for this frame (0 = none)
bool g_reduced = false;

double qpcMs() {
#ifndef _WIN32
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
#else
    static const double freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / freq;
#endif
}

// CSS cubic-bezier(x1,y1,x2,y2) solved for y at x=t (Newton + bisection fallback).
float bezier(float x1, float y1, float x2, float y2, float t) {
    auto sample = [](float a1, float a2, float s) {
        const float inv = 1 - s;
        return 3 * inv * inv * s * a1 + 3 * inv * s * s * a2 + s * s * s;
    };
    auto slope = [](float a1, float a2, float s) {
        return 3 * (1 - s) * (1 - s) * a1 + 6 * (1 - s) * s * (a2 - a1) + 3 * s * s * (1 - a2);
    };
    float s = t;
    for (int i = 0; i < 8; ++i) {
        const float x = sample(x1, x2, s) - t;
        const float d = slope(x1, x2, s);
        if (std::abs(x) < 1e-5f) return sample(y1, y2, s);
        if (std::abs(d) < 1e-6f) break;
        s -= x / d;
    }
    float lo = 0, hi = 1;
    s = t;
    for (int i = 0; i < 20; ++i) {
        const float x = sample(x1, x2, s);
        if (std::abs(x - t) < 1e-5f) break;
        if (x < t) lo = s; else hi = s;
        s = (lo + hi) * 0.5f;
    }
    return sample(y1, y2, s);
}
} // namespace

namespace frame {
double now() { return g_now; }
void begin() { g_now = g_begunAt = qpcMs(); }
void begin(double ms) {
    g_now = ms;
    g_begunAt = qpcMs();
}
void requestNext() {
    if (g_local > 0) {
        g_localRequest = true;
        return;
    }
    g_request = true;
    g_interval = 1;
}
void requestNextEvery(int vblanks) {
    if (g_local > 0) {
        g_localRequest = true;
        return;
    }
    g_request = true;
    const int v = std::clamp(vblanks, 1, 4);
    g_interval = g_interval == 0 ? v : std::min(g_interval, v);
}
int presentInterval() { return g_interval > 0 ? g_interval : 1; }
bool consumeRequest() {
    const bool r = g_request;
    g_request = false;
    g_interval = 0;
    return r;
}
double realNow() { return qpcMs(); }
double begunAt() { return g_begunAt; }
namespace {
std::atomic<double> g_refreshMs{1000.0 / 60};
}
double refreshMs() { return g_refreshMs.load(std::memory_order_relaxed); }
void setRefreshMs(double ms) {
    if (ms >= 2 && ms <= 100) g_refreshMs.store(ms, std::memory_order_relaxed);
}
double alignToRefresh(double ms) {
    const double period = refreshMs();
    const double n = std::max(1.0, std::ceil(ms / period - 0.05));
    return std::max(1.0, n * period - 1.0);
}
LocalScope::LocalScope() : outer_(g_localRequest) {
    ++g_local;
    g_localRequest = false;
}
LocalScope::~LocalScope() {
    --g_local;
    g_localRequest = g_local > 0 && (outer_ || g_localRequest);   // a nested one's request is its outer one's too
}
bool LocalScope::requested() const { return g_localRequest; }
} // namespace frame

namespace motion {
bool reduced() { return g_reduced; }
void setReduced(bool v) { g_reduced = v; }
} // namespace motion

float ease(Ease e, float t) {
    t = std::clamp(t, 0.f, 1.f);
    switch (e) {
    case Ease::Standard: return bezier(0.2f, 0.f, 0.f, 1.f, t);
    case Ease::Decelerate: return bezier(0.f, 0.f, 0.f, 1.f, t);
    case Ease::Accelerate: return bezier(0.3f, 0.f, 1.f, 1.f, t);
    case Ease::Spring: return bezier(0.34f, 1.56f, 0.64f, 1.f, t);
    case Ease::Emphasized: return bezier(0.05f, 0.7f, 0.1f, 1.f, t);
    default: return t;
    }
}

void Anim::to(float target, double durationMs, Ease e) {
    if (target == to_ && (running() || value() == target)) return;
    from_ = value();
    to_ = target;
    start_ = frame::realNow();
    duration_ = motion::reduced() ? 0 : durationMs;
    ease_ = e;
    frame::requestNext();
}

void Anim::snap(float v) {
    from_ = to_ = v;
    duration_ = 0;
}

bool Anim::running() const { return duration_ > 0 && frame::now() < start_ + duration_; }

float Anim::value() const {
    if (duration_ <= 0) return to_;
    const double t = (frame::now() - start_) / duration_;
    if (t >= 1.0) return to_;
    frame::requestNext();
    if (t <= 0) return from_;
    return from_ + (to_ - from_) * ease(ease_, static_cast<float>(t));
}

// ---------------------------------------------------------------------------------------------------
// Wheel steps and SmoothScroll

float wheel::step(float notchDip, float page) {
#ifdef _WIN32
    UINT lines = 3;
    if (!SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0)) lines = 3;
#else
    const UINT lines = static_cast<UINT>(std::max(0, sys::wheelScrollLines()));
#endif
    if (lines == 0) return 0;
    const float fullPage = page > 0 ? page : 1e9f;
#ifdef _WIN32
    if (lines == WHEEL_PAGESCROLL) return page > 0 ? page : notchDip;
#endif
    return std::min(fullPage, notchDip * static_cast<float>(lines) / 3.f);
}

float SmoothScroll::value() const {
    p_.advance(frame::now());
    if (p_.moving()) frame::requestNext();
    return p_.position();
}

bool SmoothScroll::moving() const {
    p_.advance(frame::now());
    return p_.moving();
}

void SmoothScroll::setBounds(float lo, float hi) { p_.setBounds(lo, hi, frame::now()); }

bool SmoothScroll::wheel(float notches, float notchDip, float page) {
    const float step = wheel::step(notchDip, page);
    p_.setInstant(motion::reduced());
    const bool moved = p_.wheel(notches, step, frame::realNow());
    if (p_.moving()) frame::requestNext();
    return moved;
}

void SmoothScroll::glideTo(float y, ScrollFeel feel) {
    p_.setInstant(motion::reduced());
    p_.glideTo(y, feel, frame::realNow());
    if (p_.moving()) frame::requestNext();
}

} // namespace st::ui
