// macOS bitmap storage (premultiplied 32-bit BGRA + cached CGImageRef) and ImageIO PNG encoding.
#include "gfx/Bitmap.h"

#include "core/Log.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace st::gfx {

namespace {

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

void releasePixelBuffer(void* info, const void*, size_t) {
    delete static_cast<std::shared_ptr<std::vector<uint8_t>>*>(info);
}

CGImageRef makeCGImageFromStorage(const std::shared_ptr<std::vector<uint8_t>>& pixels, int w, int h, int stride, bool) {
    if (!pixels || w <= 0 || h <= 0 || stride < w * 4) return nullptr;
    const size_t totalBytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
    if (pixels->size() < totalBytes) return nullptr;
    auto* holder = new std::shared_ptr<std::vector<uint8_t>>(pixels);
    CGDataProviderRef provider =
        CGDataProviderCreateWithData(holder, pixels->data(), totalBytes, &releasePixelBuffer);
    if (!provider) {
        delete holder;
        return nullptr;
    }

    const CGBitmapInfo info =
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
    CGImageRef img = CGImageCreate(static_cast<size_t>(w), static_cast<size_t>(h), 8, 32, static_cast<size_t>(stride),
                                   srgbSpace(), info, provider, nullptr, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    return img;
}

CGImageRef makeCGImage(const uint8_t* bgra, int w, int h, int stride, bool opaque) {
    if (!bgra || w <= 0 || h <= 0 || stride < w * 4) return nullptr;
    const size_t totalBytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, bgra, static_cast<CFIndex>(totalBytes));
    if (!data) return nullptr;
    CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider) return nullptr;

    const CGBitmapInfo info =
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
        static_cast<CGBitmapInfo>(opaque ? kCGImageAlphaNoneSkipFirst : kCGImageAlphaPremultipliedFirst);
    CGImageRef img = CGImageCreate(static_cast<size_t>(w), static_cast<size_t>(h), 8, 32, static_cast<size_t>(stride),
                                   srgbSpace(), info, provider, nullptr, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    return img;
}

} // namespace

Bitmap::Bitmap(int width, int height, int stride, const uint8_t* bgra)
    : pixels_(std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(width) * 4 * static_cast<size_t>(height), 0)),
      w_(width),
      h_(height),
      stride_(width * 4) {
    if (bgra && w_ > 0 && h_ > 0) {
        if (stride == stride_) {
            std::memcpy(pixels_->data(), bgra, pixels_->size());
        } else {
            const size_t rowBytes = static_cast<size_t>(w_) * 4;
            for (int y = 0; y < h_; ++y) {
                std::memcpy(pixels_->data() + static_cast<size_t>(y) * stride_,
                            bgra + static_cast<size_t>(y) * stride, rowBytes);
            }
        }
    }
}

Bitmap::~Bitmap() {
    if (destroyed) destroyed(this);
    if (image_) {
        CGImageRelease(image_);
        image_ = nullptr;
    }
}

uint8_t* Bitmap::data() {
    if (!pixels_) return nullptr;
    if (pixels_.use_count() > 1) {
        pixels_ = std::make_shared<std::vector<uint8_t>>(*pixels_);
    }
    return pixels_->data();
}

void Bitmap::markDirty() {
    ++generation_;
    if (image_) {
        CGImageRelease(image_);
        image_ = nullptr;
    }
}

void Bitmap::setOpaque(bool opaque) {
    if (opaque_ == opaque) return;
    opaque_ = opaque;
    if (image_) {
        CGImageRelease(image_);
        image_ = nullptr;
    }
}

CGImageRef Bitmap::cgImage() {
    if (!image_ && w_ > 0 && h_ > 0 && pixels_) {
        image_ = makeCGImageFromStorage(pixels_, w_, h_, stride_, opaque_);
    }
    return image_;
}

BitmapPtr createBitmap(const uint8_t* bgra, int width, int height, int stride) {
    if (width <= 0 || height <= 0 || stride < width * 4) return {};
    return adopt(new Bitmap(width, height, stride, bgra));
}

void updateBitmap(Bitmap* b, const uint8_t* bgra, int stride) {
    if (!b || !bgra) return;
    const auto sz = b->GetPixelSize();
    const int w = static_cast<int>(sz.width);
    const int h = static_cast<int>(sz.height);
    if (w <= 0 || h <= 0 || stride < w * 4) return;
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    for (int y = 0; y < h; ++y) {
        std::memcpy(b->data() + static_cast<size_t>(y) * b->stride(),
                    bgra + static_cast<size_t>(y) * stride, rowBytes);
    }
    b->markDirty();
}

std::vector<uint8_t> encodePng(const Pixels& px, bool opaque) {
    if (px.empty() || px.bgra.size() < static_cast<size_t>(px.stride) * static_cast<size_t>(px.height)) return {};
    @autoreleasepool {
        CGImageRef img = makeCGImage(px.bgra.data(), px.width, px.height, px.stride, opaque);
        if (!img) return {};

        CFMutableDataRef outData = CFDataCreateMutable(kCFAllocatorDefault, 0);
        if (!outData) {
            CGImageRelease(img);
            return {};
        }
        CFStringRef pngType = (__bridge CFStringRef)UTTypePNG.identifier;
        CGImageDestinationRef dest = CGImageDestinationCreateWithData(outData, pngType, 1, nullptr);
        if (!dest) {
            CFRelease(outData);
            CGImageRelease(img);
            return {};
        }
        CGImageDestinationAddImage(dest, img, nullptr);
        const bool ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
        CGImageRelease(img);

        std::vector<uint8_t> out;
        if (ok) {
            const CFIndex n = CFDataGetLength(outData);
            out.resize(static_cast<size_t>(n));
            if (n > 0) std::memcpy(out.data(), CFDataGetBytePtr(outData), static_cast<size_t>(n));
        }
        CFRelease(outData);
        return out;
    }
}

bool savePng(const Pixels& px, const std::wstring& path, bool opaque) {
    const auto bytes = encodePng(px, opaque);
    if (bytes.empty()) return false;
    std::ofstream f(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

} // namespace st::gfx
