#include "gfx/Blur.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace st::gfx {

namespace {

// Three box widths whose successive application approximates a Gaussian of `sigma` (W. Jarosz, "Fast image
// convolutions"; I. Kutskir's sizes).
void boxSizes(float sigma, int sizes[3]) {
    const float n = 3;
    const float ideal = std::sqrt(12 * sigma * sigma / n + 1);
    int lower = static_cast<int>(std::floor(ideal));
    if (lower % 2 == 0) --lower;
    const int upper = lower + 2;
    const float mIdeal = (12 * sigma * sigma - n * lower * lower - 4 * n * lower - 3 * n) / (-4.f * lower - 4.f);
    const int m = static_cast<int>(std::lround(mIdeal));
    for (int i = 0; i < 3; ++i) sizes[i] = i < m ? lower : upper;
}

// One box pass of radius `r` along a line of `count` samples `step` bytes apart, `C` channels; edges clamp.
template <int C>
void boxLine(uint8_t* line, int count, int step, int r, std::vector<uint32_t>& tmp) {
    if (r <= 0 || count <= 1) return;
    tmp.resize(static_cast<size_t>(count) * C);
    for (int i = 0; i < count; ++i)
        for (int c = 0; c < C; ++c) tmp[static_cast<size_t>(i) * C + c] = line[static_cast<size_t>(i) * step + c];
    const uint32_t window = static_cast<uint32_t>(2 * r + 1);
    uint32_t sum[C];
    for (int c = 0; c < C; ++c) {
        // Window centered on sample 0: r copies of the first sample, then samples 0..r.
        uint32_t s = tmp[c] * static_cast<uint32_t>(r);
        for (int k = 0; k <= r; ++k) s += tmp[static_cast<size_t>(std::min(k, count - 1)) * C + c];
        sum[c] = s;
    }
    const uint32_t half = window / 2;
    for (int i = 0; i < count; ++i) {
        for (int c = 0; c < C; ++c) line[static_cast<size_t>(i) * step + c] = static_cast<uint8_t>((sum[c] + half) / window);
        const int add = std::min(i + r + 1, count - 1), sub = std::max(i - r, 0);
        for (int c = 0; c < C; ++c)
            sum[c] += tmp[static_cast<size_t>(add) * C + c] - tmp[static_cast<size_t>(sub) * C + c];
    }
}

template <int C>
void blur(uint8_t* px, int w, int h, int stride, float sigma) {
    if (!px || w <= 0 || h <= 0 || sigma < 0.3f) return;
    int sizes[3];
    boxSizes(sigma, sizes);
    std::vector<uint32_t> tmp;
    for (int pass = 0; pass < 3; ++pass) {
        const int r = (sizes[pass] - 1) / 2;
        for (int y = 0; y < h; ++y) boxLine<C>(px + static_cast<size_t>(y) * stride, w, C, r, tmp);
        for (int x = 0; x < w; ++x) boxLine<C>(px + static_cast<size_t>(x) * C, h, stride, r, tmp);
    }
}

} // namespace

void blurBGRA(uint8_t* px, int width, int height, int stride, float sigma) { blur<4>(px, width, height, stride, sigma); }
void blurA8(uint8_t* px, int width, int height, int stride, float sigma) { blur<1>(px, width, height, stride, sigma); }

void saturateBGRA(uint8_t* px, int width, int height, int stride, float s) {
    if (!px || std::fabs(s - 1.f) < 0.001f) return;
    // Rows of the matrix for R, G, B (in R, G, B order); linear, so premultiplied values transform the same way.
    const float m[3][3] = {{0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s},
                           {0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s},
                           {0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s}};
    for (int y = 0; y < height; ++y) {
        uint8_t* p = px + static_cast<size_t>(y) * stride;
        for (int x = 0; x < width; ++x, p += 4) {
            const float b = p[0], g = p[1], r = p[2], a = p[3];
            const float nr = m[0][0] * r + m[0][1] * g + m[0][2] * b;
            const float ng = m[1][0] * r + m[1][1] * g + m[1][2] * b;
            const float nb = m[2][0] * r + m[2][1] * g + m[2][2] * b;
            p[2] = static_cast<uint8_t>(std::clamp(nr, 0.f, a) + 0.5f);
            p[1] = static_cast<uint8_t>(std::clamp(ng, 0.f, a) + 0.5f);
            p[0] = static_cast<uint8_t>(std::clamp(nb, 0.f, a) + 0.5f);
        }
    }
}

} // namespace st::gfx
