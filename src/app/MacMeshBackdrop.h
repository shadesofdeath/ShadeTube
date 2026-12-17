#pragma once
// Native macOS 26 Metal 4x4 bicubic MeshGradient generator for CoverBackdrop.
// Computes a slowly drifting ambient mesh gradient on the GPU strictly inside
// the convex linear hull of `colors.c[0..4]` so WCAG text contrast is preserved.
#include "app/CoverGradient.h"

#include <cstdint>

namespace st::app::mac {

// Renders `width` x `height` opaque BGRA8 pixels (row pitch `width * 4`) via Metal compute shader.
// Returns false if Metal is unavailable (caller falls back to CPU cover::renderField).
bool renderMeshBackdrop(uint32_t* outBgra, int width, int height, const cover::Fitted& colors, double driftT, bool dither);

} // namespace st::app::mac
