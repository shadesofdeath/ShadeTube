#include "gfx/Bitmap.h"

#include "core/Utf.h"

#include <cairo.h>
#include <png.h>

#include <cstdio>
#include <cstring>

namespace st::gfx {

Bitmap::Bitmap(cairo_surface_t* surface)
    : surface_(surface), w_(cairo_image_surface_get_width(surface)), h_(cairo_image_surface_get_height(surface)) {}

Bitmap::~Bitmap() {
    if (destroyed) destroyed(this);
    cairo_surface_destroy(surface_);
}

uint8_t* Bitmap::data() {
    cairo_surface_flush(surface_);
    return cairo_image_surface_get_data(surface_);
}

int Bitmap::stride() const { return cairo_image_surface_get_stride(surface_); }

void Bitmap::markDirty() {
    cairo_surface_mark_dirty(surface_);
    ++generation_;
}

BitmapPtr createBitmap(const uint8_t* bgra, int width, int height, int stride) {
    if (width <= 0 || height <= 0) return nullptr;
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(s);
        return nullptr;
    }
    BitmapPtr b = adopt(new Bitmap(s));
    if (bgra) updateBitmap(b.Get(), bgra, stride);
    return b;
}

void updateBitmap(Bitmap* b, const uint8_t* bgra, int stride) {
    if (!b || !bgra) return;
    uint8_t* dst = b->data();
    const int dstStride = b->stride();
    const auto size = b->GetPixelSize();
    const size_t row = static_cast<size_t>(size.width) * 4;
    for (uint32_t y = 0; y < size.height; ++y)
        std::memcpy(dst + static_cast<size_t>(y) * dstStride, bgra + static_cast<size_t>(y) * stride, row);
    b->markDirty();
}

namespace {

void pngWrite(png_structp png, png_bytep data, png_size_t length) {
    auto* out = static_cast<std::vector<uint8_t>*>(png_get_io_ptr(png));
    out->insert(out->end(), data, data + length);
}
void pngFlush(png_structp) {}

} // namespace

std::vector<uint8_t> encodePng(const Pixels& px, bool opaque) {
    std::vector<uint8_t> out;
    if (px.empty()) return out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return out;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return out;
    }
    // Rows un-premultiplied to straight RGBA (or RGB), as PNG stores them.
    const int channels = opaque ? 3 : 4;
    std::vector<uint8_t> rows(static_cast<size_t>(px.width) * channels * px.height);
    for (int y = 0; y < px.height; ++y) {
        const uint8_t* s = px.bgra.data() + static_cast<size_t>(y) * px.stride;
        uint8_t* d = rows.data() + static_cast<size_t>(y) * px.width * channels;
        for (int x = 0; x < px.width; ++x, s += 4, d += channels) {
            const unsigned a = s[3];
            if (opaque) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
            } else if (a == 0) {
                d[0] = d[1] = d[2] = d[3] = 0;
            } else {
                d[0] = static_cast<uint8_t>(std::min(255u, (s[2] * 255u + a / 2) / a));
                d[1] = static_cast<uint8_t>(std::min(255u, (s[1] * 255u + a / 2) / a));
                d[2] = static_cast<uint8_t>(std::min(255u, (s[0] * 255u + a / 2) / a));
                d[3] = static_cast<uint8_t>(a);
            }
        }
    }
    std::vector<png_bytep> pointers(px.height);
    for (int y = 0; y < px.height; ++y) pointers[y] = rows.data() + static_cast<size_t>(y) * px.width * channels;
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return {};
    }
    png_set_write_fn(png, &out, &pngWrite, &pngFlush);
    png_set_IHDR(png, info, static_cast<png_uint_32>(px.width), static_cast<png_uint_32>(px.height), 8,
                 opaque ? PNG_COLOR_TYPE_RGB : PNG_COLOR_TYPE_RGB_ALPHA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_rows(png, info, pointers.data());
    png_write_png(png, info, PNG_TRANSFORM_IDENTITY, nullptr);
    png_destroy_write_struct(&png, &info);
    return out;
}

bool savePng(const Pixels& px, const std::wstring& path, bool opaque) {
    const auto data = encodePng(px, opaque);
    if (data.empty()) return false;
    FILE* f = std::fopen(toUtf8(path).c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}

} // namespace st::gfx
