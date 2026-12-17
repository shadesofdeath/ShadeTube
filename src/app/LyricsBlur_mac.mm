#import <CoreGraphics/CoreGraphics.h>

#include "app/LyricsBlur_mac.h"
#include "gfx/Canvas.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace st::app::mac {

namespace {

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

void boxBlurH(const uint8_t* src, uint8_t* dst, int w, int h, int rad) {
    const int diam = rad * 2 + 1;
    const uint32_t inv = (1u << 20) / static_cast<uint32_t>(diam);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = src + static_cast<size_t>(y) * static_cast<size_t>(w) * 4;
        uint8_t* out = dst + static_cast<size_t>(y) * static_cast<size_t>(w) * 4;
        uint32_t sb = 0, sg = 0, sr = 0, sa = 0;
        for (int k = -rad; k <= rad; ++k) {
            const int x = std::clamp(k, 0, w - 1) * 4;
            sb += row[x + 0];
            sg += row[x + 1];
            sr += row[x + 2];
            sa += row[x + 3];
        }
        for (int x = 0; x < w; ++x) {
            const int oi = x * 4;
            out[oi + 0] = static_cast<uint8_t>((sb * inv) >> 20);
            out[oi + 1] = static_cast<uint8_t>((sg * inv) >> 20);
            out[oi + 2] = static_cast<uint8_t>((sr * inv) >> 20);
            out[oi + 3] = static_cast<uint8_t>((sa * inv) >> 20);
            const int addX = std::min(x + rad + 1, w - 1) * 4;
            const int subX = std::max(x - rad, 0) * 4;
            sb += row[addX + 0] - row[subX + 0];
            sg += row[addX + 1] - row[subX + 1];
            sr += row[addX + 2] - row[subX + 2];
            sa += row[addX + 3] - row[subX + 3];
        }
    }
}

void boxBlurV(const uint8_t* src, uint8_t* dst, int w, int h, int rad) {
    const int diam = rad * 2 + 1;
    const uint32_t inv = (1u << 20) / static_cast<uint32_t>(diam);
    const size_t stride = static_cast<size_t>(w) * 4;
    for (int x = 0; x < w; ++x) {
        const size_t colOff = static_cast<size_t>(x) * 4;
        uint32_t sb = 0, sg = 0, sr = 0, sa = 0;
        for (int k = -rad; k <= rad; ++k) {
            const size_t y = static_cast<size_t>(std::clamp(k, 0, h - 1)) * stride + colOff;
            sb += src[y + 0];
            sg += src[y + 1];
            sr += src[y + 2];
            sa += src[y + 3];
        }
        for (int y = 0; y < h; ++y) {
            const size_t oi = static_cast<size_t>(y) * stride + colOff;
            dst[oi + 0] = static_cast<uint8_t>((sb * inv) >> 20);
            dst[oi + 1] = static_cast<uint8_t>((sg * inv) >> 20);
            dst[oi + 2] = static_cast<uint8_t>((sr * inv) >> 20);
            dst[oi + 3] = static_cast<uint8_t>((sa * inv) >> 20);
            const size_t addY = static_cast<size_t>(std::min(y + rad + 1, h - 1)) * stride + colOff;
            const size_t subY = static_cast<size_t>(std::max(y - rad, 0)) * stride + colOff;
            sb += src[addY + 0] - src[subY + 0];
            sg += src[addY + 1] - src[subY + 1];
            sr += src[addY + 2] - src[subY + 2];
            sa += src[addY + 3] - src[subY + 3];
        }
    }
}

void fastGaussianBlur(std::vector<uint8_t>& buf, int w, int h, float sigmaPx) {
    if (sigmaPx < 0.4f || w <= 0 || h <= 0) return;
    // 3-pass box blur approximating Gaussian with standard deviation sigmaPx.
    const float wIdeal = std::sqrt((12.f * sigmaPx * sigmaPx / 3.f) + 1.f);
    int wl = static_cast<int>(std::floor(wIdeal));
    if (wl % 2 == 0) --wl;
    const int wu = wl + 2;
    const float mIdeal = (12.f * sigmaPx * sigmaPx - 3.f * wl * wl - 12.f * wl - 9.f) / (-4.f * wl - 4.f);
    const int m = static_cast<int>(std::round(mIdeal));
    std::vector<uint8_t> tmp(buf.size(), 0);
    for (int i = 0; i < 3; ++i) {
        const int rad = std::max(1, ((i < m ? wl : wu) - 1) / 2);
        boxBlurH(buf.data(), tmp.data(), w, h, rad);
        boxBlurV(tmp.data(), buf.data(), w, h, rad);
    }
}

} // namespace

bool renderBlurredLine(gfx::TextLayout* layout, float layoutW, float sigmaDip, float scale,
                       const gfx::Color& color, BlurredLine& out) {
    if (!layout || layoutW <= 0.f || sigmaDip <= 0.05f || scale <= 0.f) return false;
    const gfx::TextMetrics tm = gfx::textMetrics(layout);
    const float boxW = std::ceil(std::max(layoutW, tm.widthIncludingTrailingWhitespace));
    const float boxH = std::ceil(tm.height);
    if (boxW <= 0.f || boxH <= 0.f) return false;

    const float blurScale = std::min(scale, 1.0f);
    const float padDip = std::ceil(sigmaDip * 2.5f) + 2.f;
    const float totalDipW = boxW + padDip * 2.f;
    const float totalDipH = boxH + padDip * 2.f;
    const int pxW = std::clamp(static_cast<int>(std::ceil(totalDipW * blurScale)), 1, 4096);
    const int pxH = std::clamp(static_cast<int>(std::ceil(totalDipH * blurScale)), 1, 2048);

    const size_t stride = static_cast<size_t>(pxW) * 4;
    std::vector<uint8_t> buf(stride * static_cast<size_t>(pxH), 0);
    CGContextRef cg = CGBitmapContextCreate(buf.data(), static_cast<size_t>(pxW), static_cast<size_t>(pxH), 8, stride,
                                            srgbSpace(), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
    if (!cg) return false;
    CGContextTranslateCTM(cg, 0, static_cast<CGFloat>(pxH));
    CGContextScaleCTM(cg, static_cast<CGFloat>(blurScale), -static_cast<CGFloat>(blurScale));
    layout->draw(cg, padDip, padDip, color.withAlpha(1.f), false);
    CGContextRelease(cg);

    fastGaussianBlur(buf, pxW, pxH, sigmaDip * blurScale);

    gfx::BitmapPtr bmp = gfx::createBitmap(buf.data(), pxW, pxH, static_cast<int>(stride));
    if (!bmp) return false;

    out.bmp = std::move(bmp);
    out.padDip = padDip;
    out.dipW = static_cast<float>(pxW) / blurScale;
    out.dipH = static_cast<float>(pxH) / blurScale;
    return true;
}

} // namespace st::app::mac
