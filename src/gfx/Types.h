#pragma once
// Small geometry/color value types used across gfx and ui. All coordinates are DIPs (device-independent).
#ifdef _WIN32
#include <d2d1_3.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace st::gfx {

struct Point {
    float x = 0, y = 0;
};

struct Size {
    float w = 0, h = 0;
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;

    float left() const { return x; }
    float top() const { return y; }
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float cx() const { return x + w * 0.5f; }
    float cy() const { return y + h * 0.5f; }
    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(Point p) const { return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h; }
    bool intersects(const Rect& o) const { return x < o.right() && o.x < right() && y < o.bottom() && o.y < bottom(); }

    Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    Rect inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
    Rect offset(float dx, float dy) const { return {x + dx, y + dy, w, h}; }
    Rect intersect(const Rect& o) const {
        const float l = std::max(x, o.x), t = std::max(y, o.y);
        const float r = std::min(right(), o.right()), b = std::min(bottom(), o.bottom());
        return {l, t, std::max(0.f, r - l), std::max(0.f, b - t)};
    }
    // Centered sub-rect of the given size.
    Rect center(float cw, float ch) const { return {x + (w - cw) * 0.5f, y + (h - ch) * 0.5f, cw, ch}; }
    Rect scaled(float s) const { return center(w * s, h * s); }

#ifdef _WIN32
    D2D1_RECT_F d2d() const { return D2D1::RectF(x, y, x + w, y + h); }
#endif
};

struct Color {
    float r = 0, g = 0, b = 0, a = 1;

    static constexpr Color rgb(uint32_t hex, float alpha = 1.f) {
        return {((hex >> 16) & 0xFF) / 255.f, ((hex >> 8) & 0xFF) / 255.f, (hex & 0xFF) / 255.f, alpha};
    }
    Color withAlpha(float alpha) const { return {r, g, b, alpha}; }
    Color mulAlpha(float m) const { return {r, g, b, a * m}; }
#ifdef _WIN32
    D2D1_COLOR_F d2d() const { return {r, g, b, a}; }
#endif
    bool operator==(const Color&) const = default;

    static Color lerp(const Color& a, const Color& b, float t) {
        return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
    }
    float luminance() const;   // WCAG relative luminance
};

// HSL helpers (h 0..360, s/l 0..1) used by accent derivation.
struct Hsl {
    float h = 0, s = 0, l = 0;
};
Hsl toHsl(const Color& c);
Color fromHsl(const Hsl& hsl, float alpha = 1.f);

// Parses "#RRGGBB", "#RRGGBBAA" and "rgba(r,g,b,a)". Returns fallback on failure.
Color parseColor(const char* s, Color fallback = {});

inline float snap(float v, float scale) { return std::round(v * scale) / scale; }

// 2-D affine transform in Direct2D's layout (row vectors: x' = x * _11 + y * _21 + _31, y' = x * _12 + y * _22 + _32;
// a * b applies a first). On Windows it is D2D1::Matrix3x2F itself; elsewhere a value type with the same members and
// factory functions (the subset the app uses), so transforms are written once:
// gfx::Matrix::Scale(s, s, {cx, cy}) * gfx::Matrix::Translation(x, y).
#ifdef _WIN32
using Matrix = D2D1::Matrix3x2F;
#else
struct Matrix {
    float _11 = 1, _12 = 0, _21 = 0, _22 = 1, _31 = 0, _32 = 0;

    static Matrix Identity() { return {}; }
    static Matrix Translation(float x, float y) { return {1, 0, 0, 1, x, y}; }
    static Matrix Translation(Size s) { return Translation(s.w, s.h); }
    static Matrix Scale(float x, float y, Point center = {}) {
        return {x, 0, 0, y, center.x - x * center.x, center.y - y * center.y};
    }
    static Matrix Scale(Size s, Point center = {}) { return Scale(s.w, s.h, center); }
    // Clockwise in degrees on screen (y down) around `center`, as D2D1::Matrix3x2F::Rotation.
    static Matrix Rotation(float degrees, Point center = {}) {
        const float rad = degrees * 3.14159265358979f / 180.f;
        const float c = std::cos(rad), s = std::sin(rad);
        return {c, s, -s, c, center.x - c * center.x + s * center.y, center.y - s * center.x - c * center.y};
    }
    Matrix operator*(const Matrix& b) const {
        return {_11 * b._11 + _12 * b._21,         _11 * b._12 + _12 * b._22,
                _21 * b._11 + _22 * b._21,         _21 * b._12 + _22 * b._22,
                _31 * b._11 + _32 * b._21 + b._31, _31 * b._12 + _32 * b._22 + b._32};
    }
    Point TransformPoint(Point p) const { return {p.x * _11 + p.y * _21 + _31, p.x * _12 + p.y * _22 + _32}; }
    float Determinant() const { return _11 * _22 - _12 * _21; }
    bool IsInvertible() const { return std::abs(Determinant()) > 1e-12f; }
    bool IsIdentity() const { return _11 == 1 && _12 == 0 && _21 == 0 && _22 == 1 && _31 == 0 && _32 == 0; }
    bool Invert() {
        const float d = Determinant();
        if (std::abs(d) <= 1e-12f) return false;
        const Matrix m = *this;
        _11 = m._22 / d;
        _12 = -m._12 / d;
        _21 = -m._21 / d;
        _22 = m._11 / d;
        _31 = (m._21 * m._32 - m._22 * m._31) / d;
        _32 = (m._12 * m._31 - m._11 * m._32) / d;
        return true;
    }
    bool operator==(const Matrix&) const = default;
};
#endif

} // namespace st::gfx
