// macOS ImageIO decoder: JPEG / PNG / WebP / GIF / HEIC / BMP -> 32-bit premultiplied BGRA (sRGB),
// scaled down to targetWidth with EXIF orientation applied.
#include "gfx/ImageDecode.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace st::gfx::detail {

namespace {

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

} // namespace

Decoded decodeImage(const std::string& bytes, int targetWidth, uint64_t maxPixels) {
    if (bytes.empty()) throw std::runtime_error("empty image");
    @autoreleasepool {
        CFDataRef cfData = CFDataCreateWithBytesNoCopy(
            kCFAllocatorDefault, reinterpret_cast<const UInt8*>(bytes.data()),
            static_cast<CFIndex>(bytes.size()), kCFAllocatorNull);
        if (!cfData) throw std::runtime_error("image buffer allocation failed");

        NSDictionary* srcOpts = @{
            (__bridge NSString*)kCGImageSourceShouldCache : @NO,
        };
        CGImageSourceRef src = CGImageSourceCreateWithData(cfData, (__bridge CFDictionaryRef)srcOpts);
        CFRelease(cfData);
        if (!src || CGImageSourceGetCount(src) == 0) {
            if (src) CFRelease(src);
            throw std::runtime_error("unsupported or corrupt image");
        }

        NSDictionary* props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr));
        const uint64_t rawW = [props[(__bridge NSString*)kCGImagePropertyPixelWidth] unsignedLongLongValue];
        const uint64_t rawH = [props[(__bridge NSString*)kCGImagePropertyPixelHeight] unsignedLongLongValue];
        const int orient = [props[(__bridge NSString*)kCGImagePropertyOrientation] intValue];
        const bool swapped = (orient >= 5 && orient <= 8);
        const uint64_t srcW = swapped ? rawH : rawW;
        const uint64_t srcH = swapped ? rawW : rawH;
        if (srcW == 0 || srcH == 0) {
            CFRelease(src);
            throw std::runtime_error("invalid image dimensions");
        }
        if (srcW > maxPixels / std::max<uint64_t>(1, srcH)) {
            // Only throw if targetWidth doesn't downscale it well within maxPixels.
            if (targetWidth <= 0 || srcW <= static_cast<uint64_t>(targetWidth)) {
                CFRelease(src);
                throw std::runtime_error("image exceeds pixel limit");
            }
        }

        CGImageRef cgImg = nullptr;
        if (targetWidth > 0 && srcW > static_cast<uint64_t>(targetWidth)) {
            const double scale = static_cast<double>(targetWidth) / static_cast<double>(srcW);
            const int dstW = std::max(1, targetWidth);
            const int dstH = std::max(1, static_cast<int>(std::lround(static_cast<double>(srcH) * scale)));
            const int maxDim = std::max(dstW, dstH);
            NSDictionary* thumbOpts = @{
                (__bridge NSString*)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
                (__bridge NSString*)kCGImageSourceCreateThumbnailWithTransform : @YES,
                (__bridge NSString*)kCGImageSourceShouldCacheImmediately : @YES,
                (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize : @(maxDim),
            };
            cgImg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)thumbOpts);
        } else {
            NSDictionary* thumbOpts = @{
                (__bridge NSString*)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
                (__bridge NSString*)kCGImageSourceCreateThumbnailWithTransform : @YES,
                (__bridge NSString*)kCGImageSourceShouldCacheImmediately : @YES,
                (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize : @(std::max(srcW, srcH)),
            };
            cgImg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)thumbOpts);
            if (!cgImg) cgImg = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
        }
        CFRelease(src);
        if (!cgImg) throw std::runtime_error("failed to decode image");

        const size_t w = CGImageGetWidth(cgImg);
        const size_t h = CGImageGetHeight(cgImg);
        if (w == 0 || h == 0 || w > maxPixels / std::max<size_t>(1, h)) {
            CGImageRelease(cgImg);
            throw std::runtime_error("decoded image exceeds limits");
        }

        Decoded out;
        out.width = static_cast<uint32_t>(w);
        out.height = static_cast<uint32_t>(h);
        out.stride = out.width * 4;
        const size_t totalBytes = static_cast<size_t>(out.stride) * out.height;
        const CGImageAlphaInfo srcAlpha = CGImageGetAlphaInfo(cgImg);
        const bool srcOpaque = (srcAlpha == kCGImageAlphaNone || srcAlpha == kCGImageAlphaNoneSkipFirst ||
                                srcAlpha == kCGImageAlphaNoneSkipLast);
        out.opaque = srcOpaque;
        out.pixels.resize(totalBytes);

        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        CGContextRef ctx = CGBitmapContextCreate(out.pixels.data(), w, h, 8, out.stride, srgbSpace(), info);
        if (!ctx) {
            CGImageRelease(cgImg);
            throw std::runtime_error("CGBitmapContextCreate failed");
        }
        if (!srcOpaque) {
            std::memset(out.pixels.data(), 0, totalBytes);
        } else {
            CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        }
        CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), cgImg);
        CGContextRelease(ctx);
        CGImageRelease(cgImg);
        if (!out.opaque) {
            bool allOpaque = true;
            const uint8_t* p = out.pixels.data();
            for (size_t i = 3; i < totalBytes; i += 4) {
                if (p[i] != 0xff) {
                    allOpaque = false;
                    break;
                }
            }
            out.opaque = allOpaque;
        }
        return out;
    }
}

} // namespace st::gfx::detail
