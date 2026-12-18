#pragma once
// Picture decoding for gfx::ImageCache (private to gfx): JPEG / PNG / WebP / GIF / BMP bytes -> 32-bit premultiplied
// BGRA, scaled down (never up) to at most `targetWidth` pixels wide with a good filter. Worker threads.
// Windows: WIC (ImageDecode_win.cpp). Linux: libjpeg-turbo, libpng, libwebp (ImageDecode_linux.cpp).
#include "gfx/Types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace st::gfx::detail {

struct Decoded {
    std::vector<uint8_t> pixels;
    uint32_t width = 0, height = 0, stride = 0;
    std::optional<Color> accent;
    bool opaque = false;
};

// Throws std::runtime_error when the bytes are not a picture it can read, or one larger than `maxPixels`.
Decoded decodeImage(const std::string& bytes, int targetWidth, uint64_t maxPixels);

} // namespace st::gfx::detail
