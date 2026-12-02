#pragma once
// CPU pixel effects for the Linux backend (Direct2D does these on the GPU on Windows): a Gaussian blur approximated by
// three box blurs (each O(1) per pixel, any radius) and Direct2D's Saturation effect. Pixels are premultiplied BGRA
// (cairo's ARGB32) or 8-bit alpha (A8); edges clamp (Direct2D's hard border mode).
#include <cstdint>

namespace st::gfx {

void blurBGRA(uint8_t* px, int width, int height, int stride, float sigma);
void blurA8(uint8_t* px, int width, int height, int stride, float sigma);
// The feColorMatrix "saturate" matrix (0 = gray, 1 = unchanged, > 1 = more vivid), in place.
void saturateBGRA(uint8_t* px, int width, int height, int stride, float saturation);

} // namespace st::gfx
