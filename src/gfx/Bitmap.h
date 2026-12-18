#pragma once
// gfx::Bitmap: a picture the Canvas can draw (covers, baked effects, video frames). On Windows it is a Direct2D bitmap
// (ID2D1Bitmap1, a device object: the idle release and device loss drop it); on Linux a cairo image surface (32-bit
// premultiplied ARGB, which is B, G, R, A in memory: the same bytes as Windows' 32bpp PBGRA). Both report their size
// with GetSize() (DIPs at 96 DPI, i.e. pixels) and GetPixelSize().
#include "gfx/ComPtr.h"
#include "gfx/Types.h"

#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#include <d2d1_3.h>

namespace st::gfx {
using Bitmap = ID2D1Bitmap1;
}
#elif defined(ST_NATIVE_MAC)
#include <memory>
typedef struct CGImage* CGImageRef;

namespace st::gfx {

class Bitmap : public RefCounted {
public:
    Bitmap(int width, int height, int stride, const uint8_t* bgra);
    struct SizeF {
        float width = 0, height = 0;
    };
    struct SizeU {
        uint32_t width = 0, height = 0;
    };
    SizeF GetSize() const { return {static_cast<float>(w_), static_cast<float>(h_)}; }
    SizeU GetPixelSize() const { return {static_cast<uint32_t>(w_), static_cast<uint32_t>(h_)}; }
    uint8_t* data();
    const uint8_t* data() const { return pixels_ ? pixels_->data() : nullptr; }
    int stride() const { return stride_; }
    void markDirty();
    void setOpaque(bool opaque);
    bool opaque() const { return opaque_; }
    uint32_t generation() const { return generation_; }
    CGImageRef cgImage();
    static inline void (*destroyed)(Bitmap*) = nullptr;

private:
    ~Bitmap() override;
    std::shared_ptr<std::vector<uint8_t>> pixels_;
    int w_ = 0, h_ = 0, stride_ = 0;
    uint32_t generation_ = 0;
    bool opaque_ = false;
    CGImageRef image_ = nullptr;
};

} // namespace st::gfx
#else
typedef struct _cairo_surface cairo_surface_t;

namespace st::gfx {

class Bitmap : public RefCounted {
public:
    // Takes over the reference of `surface` (an image surface, CAIRO_FORMAT_ARGB32).
    explicit Bitmap(cairo_surface_t* surface);
    cairo_surface_t* surface() const { return surface_; }
    struct SizeF {
        float width = 0, height = 0;
    };
    struct SizeU {
        uint32_t width = 0, height = 0;
    };
    SizeF GetSize() const { return {static_cast<float>(w_), static_cast<float>(h_)}; }
    SizeU GetPixelSize() const { return {static_cast<uint32_t>(w_), static_cast<uint32_t>(h_)}; }
    // The pixels (premultiplied BGRA, stride()), for code that writes them in place (video frames). Call
    // markDirty() after writing.
    uint8_t* data();
    int stride() const;
    void markDirty();
    // Changes with every markDirty(): a copy made of the pixels (Android's GPU texture, Canvas_skia) is out of date.
    uint32_t generation() const { return generation_; }
    // Called as a bitmap goes (any thread): Canvas_skia drops its copy.
    static inline void (*destroyed)(Bitmap*) = nullptr;

private:
    ~Bitmap() override;
    cairo_surface_t* surface_;
    int w_ = 0, h_ = 0;
    uint32_t generation_ = 0;
};

} // namespace st::gfx
#endif

namespace st::gfx {

using BitmapPtr = ComPtr<Bitmap>;

// A bitmap from 32-bit premultiplied BGRA pixels (`stride` bytes a row). UI thread (Windows: on the shared device).
// nullptr on failure (no device, out of memory).
BitmapPtr createBitmap(const uint8_t* bgra, int width, int height, int stride);
// Replaces all pixels of `b` (the same size; premultiplied BGRA, `stride` bytes a row).
void updateBitmap(Bitmap* b, const uint8_t* bgra, int stride);
// Its pixel size.
inline Size bitmapSize(const Bitmap* b) {
    if (!b) return {};
    const auto s = const_cast<Bitmap*>(b)->GetPixelSize();
    return {static_cast<float>(s.width), static_cast<float>(s.height)};
}

// 32-bit premultiplied BGRA pixels on the CPU (offscreen renders read back, PNG export).
struct Pixels {
    std::vector<uint8_t> bgra;
    int width = 0, height = 0, stride = 0;
    bool empty() const { return width <= 0 || height <= 0; }
};
// Encodes `px` as PNG (alpha kept; `opaque`: written without alpha, as 24-bit RGB). Empty on failure.
std::vector<uint8_t> encodePng(const Pixels& px, bool opaque = false);
// Writes `px` as a PNG file. False on failure.
bool savePng(const Pixels& px, const std::wstring& path, bool opaque = false);

} // namespace st::gfx
