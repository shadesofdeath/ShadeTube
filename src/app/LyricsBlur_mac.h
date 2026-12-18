#pragma once
// CoreImage GPU Gaussian blur helper for progressive lyric line focus clearing on macOS 26.
#include "gfx/Bitmap.h"
#include "gfx/Text.h"
#include "gfx/Types.h"

namespace st::app::mac {

struct BlurredLine {
    gfx::BitmapPtr bmp;
    float padDip = 0;
    float dipW = 0;
    float dipH = 0;
};

// Rasterizes `layout` (in `color` at alpha 1.0) into a padded bitmap, blurs it with
// CoreImage CIGaussianBlur (`sigmaDip`), and returns the blurred bitmap + DIP padding.
bool renderBlurredLine(gfx::TextLayout* layout, float layoutW, float sigmaDip, float scale,
                       const gfx::Color& color, BlurredLine& out);

} // namespace st::app::mac
