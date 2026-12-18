#include "gfx/Canvas.h"

// Native macOS CoreGraphics Canvas implementation. The backing CGContext draws in top-down device pixels (0,0 top-left,
// +y down, baseCTM_ = Translate(0, h) * Scale(1, -1) or equivalent pixel matrix). Canvas tracks its own DIP transform
// stack (`current_`) and applies `(current_ * scale) * baseCTM_` to the CGContext.

#include "gfx/Blur.h"
#include "gfx/Icons.h"
#include "gfx/Theme.h"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <list>
#include <mutex>
#include <numbers>
#include <string.h>
#include <string>
#include <unordered_map>

namespace st::gfx {

namespace {

constexpr double kPi = std::numbers::pi;

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

void addRoundedPath(CGContextRef cg, const Rect& r, float radius) {
    CGContextBeginPath(cg);
    const CGFloat rad = std::min({static_cast<CGFloat>(radius), static_cast<CGFloat>(r.w) * 0.5, static_cast<CGFloat>(r.h) * 0.5});
    if (rad <= 0.01) {
        CGContextAddRect(cg, CGRectMake(r.x, r.y, r.w, r.h));
        return;
    }
    const CGFloat x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
    CGContextMoveToPoint(cg, x0 + rad, y0);
    CGContextAddLineToPoint(cg, x1 - rad, y0);
    CGContextAddArcToPoint(cg, x1, y0, x1, y0 + rad, rad);
    CGContextAddLineToPoint(cg, x1, y1 - rad);
    CGContextAddArcToPoint(cg, x1, y1, x1 - rad, y1, rad);
    CGContextAddLineToPoint(cg, x0 + rad, y1);
    CGContextAddArcToPoint(cg, x0, y1, x0, y1 - rad, rad);
    CGContextAddLineToPoint(cg, x0, y0 + rad);
    CGContextAddArcToPoint(cg, x0, y0, x0 + rad, y0, rad);
    CGContextClosePath(cg);
}

CGGradientRef makeGradient(const std::pair<float, Color>* stops, size_t count) {
    const size_t n = std::min<size_t>(count, 32);
    CGFloat comps[32 * 4];
    CGFloat locs[32];
    for (size_t i = 0; i < n; ++i) {
        const Color& c = stops[i].second;
        locs[i] = std::clamp(stops[i].first, 0.f, 1.f);
        comps[i * 4 + 0] = std::clamp(c.r, 0.f, 1.f);
        comps[i * 4 + 1] = std::clamp(c.g, 0.f, 1.f);
        comps[i * 4 + 2] = std::clamp(c.b, 0.f, 1.f);
        comps[i * 4 + 3] = std::clamp(c.a, 0.f, 1.f);
    }
    return CGGradientCreateWithColorComponents(srgbSpace(), comps, locs, n);
}

std::mutex g_fadePoolMu;
std::vector<std::unique_ptr<std::vector<uint8_t>>> g_fadePool;

std::unique_ptr<std::vector<uint8_t>> acquireFadeBuffer(size_t bytes) {
    {
        std::lock_guard lock(g_fadePoolMu);
        if (!g_fadePool.empty()) {
            auto buf = std::move(g_fadePool.back());
            g_fadePool.pop_back();
            buf->resize(bytes);
            std::memset(buf->data(), 0, bytes);
            return buf;
        }
    }
    return std::make_unique<std::vector<uint8_t>>(bytes, 0);
}

void releaseFadeBuffer(std::unique_ptr<std::vector<uint8_t>> buf) {
    if (!buf) return;
    if (buf->size() > (32u << 20)) return;
    std::lock_guard lock(g_fadePoolMu);
    if (g_fadePool.size() < 4) {
        g_fadePool.push_back(std::move(buf));
    }
}

struct FadeHolder {
    std::unique_ptr<std::vector<uint8_t>> buf;
};

void releaseFadeData(void* info, const void*, size_t) {
    auto* h = static_cast<FadeHolder*>(info);
    releaseFadeBuffer(std::move(h->buf));
    delete h;
}

CGInterpolationQuality interpQuality(Interp i) {
    switch (i) {
        case Interp::Nearest: return kCGInterpolationNone;
        case Interp::Linear: return kCGInterpolationMedium;
        case Interp::Cubic: return kCGInterpolationHigh;
        case Interp::HighQuality: return kCGInterpolationHigh;
    }
    return kCGInterpolationHigh;
}

void drawUprightMask(CGContextRef cg, CGImageRef mask, float x, float y, float w, float h, const Color& c) {
    CGContextSaveGState(cg);
    CGContextTranslateCTM(cg, x, y + h);
    CGContextScaleCTM(cg, 1.0, -1.0);
    CGContextClipToMask(cg, CGRectMake(0, 0, w, h), mask);
    CGContextSetRGBFillColor(cg, std::clamp(c.r, 0.f, 1.f), std::clamp(c.g, 0.f, 1.f),
                             std::clamp(c.b, 0.f, 1.f), std::clamp(c.a, 0.f, 1.f));
    CGContextFillRect(cg, CGRectMake(0, 0, w, h));
    CGContextRestoreGState(cg);
}

void drawUprightImage(CGContextRef cg, CGImageRef img, float x, float y, float w, float h, float opacity,
                      CGInterpolationQuality quality) {
    CGContextSaveGState(cg);
    CGContextSetAlpha(cg, std::clamp(opacity, 0.f, 1.f));
    CGContextTranslateCTM(cg, x, y + h);
    CGContextScaleCTM(cg, 1.0, -1.0);
    CGContextSetInterpolationQuality(cg, quality);
    CGContextDrawImage(cg, CGRectMake(0, 0, w, h), img);
    CGContextRestoreGState(cg);
}

// ---- shadow masks -------------------------------------------------------------------------------------------------
struct ShadowMask {
    CGImageRef image = nullptr;
    int sw = 0, sh = 0;
    int pad = 0;
    size_t bytes = 0;
};

struct ShadowCache {
    std::unordered_map<std::string, std::pair<ShadowMask, std::list<std::string>::iterator>> map;
    std::list<std::string> lru;
    size_t bytes = 0;
    static constexpr size_t kBudget = 16u << 20;

    void clear() {
        for (auto& [k, v] : map) {
            if (v.first.image) CGImageRelease(v.first.image);
        }
        map.clear();
        lru.clear();
        bytes = 0;
    }

    const ShadowMask* get(int w, int h, int radius, int blur) {
        const std::string key = std::to_string(w) + "x" + std::to_string(h) + "r" + std::to_string(radius) + "b" +
                                std::to_string(blur);
        if (auto it = map.find(key); it != map.end()) {
            lru.splice(lru.begin(), lru, it->second.second);
            return &it->second.first;
        }
        static const int hook = Device::get().addReleaseHook([this] { clear(); });
        (void)hook;
        ShadowMask m;
        m.pad = blur + 1;
        m.sw = w + 2 * m.pad;
        m.sh = h + 2 * m.pad;
        std::vector<uint8_t> alpha(static_cast<size_t>(m.sw) * static_cast<size_t>(m.sh), 0);
        CGContextRef bmp = CGBitmapContextCreate(alpha.data(), static_cast<size_t>(m.sw), static_cast<size_t>(m.sh),
                                                 8, static_cast<size_t>(m.sw), nullptr,
                                                 static_cast<CGBitmapInfo>(kCGImageAlphaOnly));
        if (!bmp) return nullptr;
        CGContextTranslateCTM(bmp, 0, m.sh);
        CGContextScaleCTM(bmp, 1.0, -1.0);
        addRoundedPath(bmp, {static_cast<float>(m.pad), static_cast<float>(m.pad), static_cast<float>(w), static_cast<float>(h)},
                       static_cast<float>(radius));
        CGContextSetGrayFillColor(bmp, 0.0, 1.0);
        CGContextFillPath(bmp);
        CGContextRelease(bmp);

        if (blur > 0) blurA8(alpha.data(), m.sw, m.sh, m.sw, blur / 3.f);

        CFDataRef data = CFDataCreate(kCFAllocatorDefault, alpha.data(), static_cast<CFIndex>(alpha.size()));
        if (!data) return nullptr;
        CGDataProviderRef prov = CGDataProviderCreateWithCFData(data);
        CFRelease(data);
        if (!prov) return nullptr;
        m.image = CGImageCreate(static_cast<size_t>(m.sw), static_cast<size_t>(m.sh), 8, 8,
                                static_cast<size_t>(m.sw), nullptr, static_cast<CGBitmapInfo>(kCGImageAlphaOnly),
                                prov, nullptr, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(prov);
        if (!m.image) return nullptr;

        m.bytes = alpha.size();
        bytes += m.bytes;
        lru.push_front(key);
        map[key] = {m, lru.begin()};
        while (bytes > kBudget && lru.size() > 1) {
            auto victim = map.find(lru.back());
            bytes -= victim->second.first.bytes;
            if (victim->second.first.image) CGImageRelease(victim->second.first.image);
            map.erase(victim);
            lru.pop_back();
        }
        return &map.find(key)->second.first;
    }
};
ShadowCache g_shadows;

// ---- blurred images -----------------------------------------------------------------------------------------------
struct BlurEntry {
    BitmapPtr source;
    uint32_t gen = 0;
    int w = 0, h = 0;
    float cover = 0, blur = 0, saturation = 0, factor = 1;
    CGImageRef result = nullptr;
};
std::vector<BlurEntry> g_blurs;

void clearBlurs() {
    for (auto& e : g_blurs) {
        if (e.result) CGImageRelease(e.result);
    }
    g_blurs.clear();
}

// ---- cached 1D linear gradient strips -----------------------------------------------------------------------------
struct LinearRampKey {
    bool vertical = true;
    int lenPx = 1;
    int64_t t0Q = 0;
    int64_t t1Q = 0;
    uint8_t count = 0;
    uint16_t locs[8]{};
    uint16_t rgba[8 * 4]{};

    bool operator==(const LinearRampKey& o) const {
        if (vertical != o.vertical || lenPx != o.lenPx || t0Q != o.t0Q || t1Q != o.t1Q || count != o.count) return false;
        for (uint8_t i = 0; i < count; ++i) {
            if (locs[i] != o.locs[i]) return false;
            const size_t base = static_cast<size_t>(i) * 4;
            if (rgba[base] != o.rgba[base] || rgba[base + 1] != o.rgba[base + 1] ||
                rgba[base + 2] != o.rgba[base + 2] || rgba[base + 3] != o.rgba[base + 3])
                return false;
        }
        return true;
    }
};

struct LinearRampKeyHash {
    size_t operator()(const LinearRampKey& k) const {
        size_t h = std::hash<int>{}(k.lenPx) ^ (static_cast<size_t>(k.vertical) << 16) ^
                   (static_cast<size_t>(k.count) << 17);
        h ^= static_cast<size_t>(k.t0Q) * 1315423911u;
        h ^= static_cast<size_t>(k.t1Q) * 2654435761u;
        for (uint8_t i = 0; i < k.count; ++i) {
            h = (h * 131) ^ k.locs[i];
            const size_t base = static_cast<size_t>(i) * 4;
            h = (h * 131) ^ (static_cast<size_t>(k.rgba[base]) | (static_cast<size_t>(k.rgba[base + 1]) << 16));
            h = (h * 131) ^ (static_cast<size_t>(k.rgba[base + 2]) | (static_cast<size_t>(k.rgba[base + 3]) << 16));
        }
        return h;
    }
};

struct LinearRampCache {
    struct Entry {
        CGImageRef img = nullptr;
        std::list<LinearRampKey>::iterator lruIt;
    };
    std::unordered_map<LinearRampKey, Entry, LinearRampKeyHash> map;
    std::list<LinearRampKey> lru;
    static constexpr size_t kMaxEntries = 64;

    void clear() {
        for (auto& [k, e] : map) {
            if (e.img) CGImageRelease(e.img);
        }
        map.clear();
        lru.clear();
    }

    CGImageRef get(bool vertical, int lenPx, double t0, double t1, const std::pair<float, Color>* stops, size_t count) {
        if (count == 0 || count > 8 || lenPx <= 0 || lenPx > 4096) return nullptr;
        if (!std::isfinite(t0) || !std::isfinite(t1) || std::abs(t0) > 1024.0 || std::abs(t1) > 1024.0) return nullptr;

        LinearRampKey key{};
        key.vertical = vertical;
        key.lenPx = lenPx;
        key.t0Q = static_cast<int64_t>(std::llround(t0 * 65536.0));
        key.t1Q = static_cast<int64_t>(std::llround(t1 * 65536.0));
        key.count = static_cast<uint8_t>(count);
        for (size_t i = 0; i < count; ++i) {
            key.locs[i] = static_cast<uint16_t>(std::lround(std::clamp(stops[i].first, 0.f, 1.f) * 65535.f));
            const Color& c = stops[i].second;
            const size_t base = i * 4;
            key.rgba[base + 0] = static_cast<uint16_t>(std::lround(std::clamp(c.r, 0.f, 1.f) * 65535.f));
            key.rgba[base + 1] = static_cast<uint16_t>(std::lround(std::clamp(c.g, 0.f, 1.f) * 65535.f));
            key.rgba[base + 2] = static_cast<uint16_t>(std::lround(std::clamp(c.b, 0.f, 1.f) * 65535.f));
            key.rgba[base + 3] = static_cast<uint16_t>(std::lround(std::clamp(c.a, 0.f, 1.f) * 65535.f));
        }

        if (auto it = map.find(key); it != map.end()) {
            lru.splice(lru.begin(), lru, it->second.lruIt);
            return it->second.img;
        }

        static const int hook = Device::get().addReleaseHook([this] { clear(); });
        (void)hook;

        const size_t bytes = static_cast<size_t>(lenPx) * 4;
        std::vector<uint8_t> px(bytes);
        const double qt0 = static_cast<double>(key.t0Q) / 65536.0;
        const double qt1 = static_cast<double>(key.t1Q) / 65536.0;
        const double dt = (qt1 - qt0) / static_cast<double>(lenPx);
        size_t stopIdx = 0;
        for (int i = 0; i < lenPx; ++i) {
            const float u = static_cast<float>(std::clamp(qt0 + (static_cast<double>(i) + 0.5) * dt, 0.0, 1.0));
            while (stopIdx + 1 < count && u > std::clamp(stops[stopIdx + 1].first, 0.f, 1.f)) {
                ++stopIdx;
            }
            Color col = stops[stopIdx].second;
            if (stopIdx + 1 < count) {
                const float u0 = std::clamp(stops[stopIdx].first, 0.f, 1.f);
                const float u1 = std::clamp(stops[stopIdx + 1].first, 0.f, 1.f);
                const float span = u1 - u0;
                if (span > 1e-6f) {
                    const float f = std::clamp((u - u0) / span, 0.f, 1.f);
                    const Color& b = stops[stopIdx + 1].second;
                    col.r += (b.r - col.r) * f;
                    col.g += (b.g - col.g) * f;
                    col.b += (b.b - col.b) * f;
                    col.a += (b.a - col.a) * f;
                } else if (u >= u1) {
                    col = stops[stopIdx + 1].second;
                }
            }
            const float a = std::clamp(col.a, 0.f, 1.f);
            const uint8_t ua = static_cast<uint8_t>(std::lround(a * 255.f));
            const uint8_t ur = static_cast<uint8_t>(std::lround(std::clamp(col.r, 0.f, 1.f) * a * 255.f));
            const uint8_t ug = static_cast<uint8_t>(std::lround(std::clamp(col.g, 0.f, 1.f) * a * 255.f));
            const uint8_t ub = static_cast<uint8_t>(std::lround(std::clamp(col.b, 0.f, 1.f) * a * 255.f));
            const size_t off = static_cast<size_t>(i) * 4;
            px[off + 0] = ub;
            px[off + 1] = ug;
            px[off + 2] = ur;
            px[off + 3] = ua;
        }

        CFDataRef data = CFDataCreate(kCFAllocatorDefault, px.data(), static_cast<CFIndex>(bytes));
        if (!data) return nullptr;
        CGDataProviderRef prov = CGDataProviderCreateWithCFData(data);
        CFRelease(data);
        if (!prov) return nullptr;

        const int w = vertical ? 1 : lenPx;
        const int h = vertical ? lenPx : 1;
        const size_t bpr = static_cast<size_t>(w) * 4;
        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        CGImageRef img = CGImageCreate(static_cast<size_t>(w), static_cast<size_t>(h), 8, 32, bpr, srgbSpace(), info,
                                       prov, nullptr, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(prov);
        if (!img) return nullptr;

        lru.push_front(key);
        map[key] = {img, lru.begin()};
        while (lru.size() > kMaxEntries) {
            auto victim = map.find(lru.back());
            if (victim != map.end()) {
                if (victim->second.img) CGImageRelease(victim->second.img);
                map.erase(victim);
            }
            lru.pop_back();
        }
        return img;
    }
};
LinearRampCache g_ramps;

// ---- cached pre-scaled & pre-rounded bitmaps -----------------------------------------------------------------------
struct ScaledImageKey {
    const Bitmap* bmp = nullptr;
    uint32_t gen = 0;
    int w = 0;
    int h = 0;
    int radQ = 0;
    bool operator==(const ScaledImageKey& o) const = default;
};

struct ScaledImageKeyHash {
    size_t operator()(const ScaledImageKey& k) const {
        size_t h = std::hash<const void*>{}(k.bmp);
        h ^= static_cast<size_t>(k.gen) * 1315423911u;
        h ^= static_cast<size_t>(k.w) * 2654435761u;
        h = (h * 131) ^ static_cast<size_t>(k.h);
        h = (h * 131) ^ static_cast<size_t>(k.radQ);
        return h;
    }
};

void releaseScaledPixels(void* info, const void*, size_t) {
    delete static_cast<std::shared_ptr<std::vector<uint8_t>>*>(info);
}

void eraseScaledBitmap(Bitmap* b);

struct ScaledImageCache {
    struct Entry {
        CGImageRef img = nullptr;
        size_t bytes = 0;
        std::list<ScaledImageKey>::iterator lruIt;
    };
    std::mutex mu;
    std::unordered_map<ScaledImageKey, Entry, ScaledImageKeyHash> map;
    std::unordered_map<const Bitmap*, std::vector<ScaledImageKey>> byBitmap;
    std::list<ScaledImageKey> lru;
    std::array<ScaledImageKey, 16> recentLarge{};
    size_t recentPos = 0;
    size_t bytes = 0;
    static constexpr size_t kBudget = 96u << 20;
    static constexpr size_t kMaxEntryBytes = 16u << 20;
    static constexpr size_t kTwoHitThreshold = 1u << 20;

    void clear() {
        std::lock_guard lock(mu);
        for (auto& [k, e] : map) {
            if (e.img) CGImageRelease(e.img);
        }
        map.clear();
        byBitmap.clear();
        lru.clear();
        bytes = 0;
    }

    void eraseBitmap(const Bitmap* bmp) {
        if (!bmp) return;
        std::lock_guard lock(mu);
        auto bi = byBitmap.find(bmp);
        if (bi == byBitmap.end()) return;
        for (const auto& k : bi->second) {
            if (auto it = map.find(k); it != map.end()) {
                bytes -= it->second.bytes;
                if (it->second.img) CGImageRelease(it->second.img);
                lru.erase(it->second.lruIt);
                map.erase(it);
            }
        }
        byBitmap.erase(bi);
    }

    CGImageRef get(Bitmap* bmp, int dstW, int dstH, int radQ) {
        if (!bmp || dstW <= 0 || dstH <= 0) return nullptr;
        const size_t entryBytes = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4;
        if (entryBytes > kMaxEntryBytes) return nullptr;

        static std::once_flag initFlag;
        std::call_once(initFlag, [this] {
            Device::get().addReleaseHook([this] { clear(); });
            if (!Bitmap::destroyed) {
                Bitmap::destroyed = &eraseScaledBitmap;
            }
        });
        const ScaledImageKey key{bmp, bmp->generation(), dstW, dstH, radQ};
        {
            std::lock_guard lock(mu);
            if (auto it = map.find(key); it != map.end()) {
                lru.splice(lru.begin(), lru, it->second.lruIt);
                return CGImageRetain(it->second.img);
            }
            if (entryBytes > kTwoHitThreshold) {
                bool seen = false;
                for (const auto& r : recentLarge) {
                    if (r == key) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) {
                    recentLarge[recentPos++ & 15] = key;
                    return nullptr;
                }
            }
        }

        CGImageRef srcImg = bmp->cgImage();
        const auto sz = bmp->GetSize();
        if (!srcImg || sz.width <= 0 || sz.height <= 0) return nullptr;

        const float dstAspect = static_cast<float>(dstW) / static_cast<float>(dstH);
        const float srcAspect = sz.width / sz.height;
        Rect src{0, 0, sz.width, sz.height};
        if (srcAspect > dstAspect) {
            src.w = sz.height * dstAspect;
            src.x = (sz.width - src.w) * 0.5f;
        } else if (srcAspect < dstAspect) {
            src.h = sz.width / dstAspect;
            src.y = (sz.height - src.h) * 0.5f;
        }

        auto pixels = std::make_shared<std::vector<uint8_t>>(entryBytes, 0);
        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        CGContextRef off = CGBitmapContextCreate(pixels->data(), static_cast<size_t>(dstW), static_cast<size_t>(dstH), 8,
                                                 static_cast<size_t>(dstW) * 4, srgbSpace(), info);
        if (!off) return nullptr;
        CGContextTranslateCTM(off, 0, dstH);
        CGContextScaleCTM(off, 1.0, -1.0);
        if (radQ > 0) {
            addRoundedPath(off, {0, 0, static_cast<float>(dstW), static_cast<float>(dstH)},
                           static_cast<float>(radQ) * 0.25f);
            CGContextClip(off);
        }
        const float sx = static_cast<float>(dstW) / src.w, sy = static_cast<float>(dstH) / src.h;
        drawUprightImage(off, srcImg, -src.x * sx, -src.y * sy, sz.width * sx, sz.height * sy, 1.f,
                         kCGInterpolationMedium);
        CGContextRelease(off);

        auto* holder = new std::shared_ptr<std::vector<uint8_t>>(std::move(pixels));
        CGDataProviderRef prov = CGDataProviderCreateWithData(holder, (*holder)->data(), entryBytes, &releaseScaledPixels);
        if (!prov) {
            delete holder;
            return nullptr;
        }
        CGImageRef img = CGImageCreate(static_cast<size_t>(dstW), static_cast<size_t>(dstH), 8, 32,
                                       static_cast<size_t>(dstW) * 4, srgbSpace(), info, prov, nullptr, false,
                                       kCGRenderingIntentDefault);
        CGDataProviderRelease(prov);
        if (!img) return nullptr;

        std::lock_guard lock(mu);
        if (auto it = map.find(key); it != map.end()) {
            CGImageRelease(img);
            lru.splice(lru.begin(), lru, it->second.lruIt);
            return CGImageRetain(it->second.img);
        }
        lru.push_front(key);
        map[key] = {img, entryBytes, lru.begin()};
        byBitmap[bmp].push_back(key);
        bytes += entryBytes;
        while (bytes > kBudget && lru.size() > 1) {
            const ScaledImageKey vkey = lru.back();
            lru.pop_back();
            if (auto it = map.find(vkey); it != map.end()) {
                bytes -= it->second.bytes;
                if (it->second.img) CGImageRelease(it->second.img);
                map.erase(it);
            }
            if (auto bi = byBitmap.find(vkey.bmp); bi != byBitmap.end()) {
                auto& vec = bi->second;
                vec.erase(std::remove(vec.begin(), vec.end(), vkey), vec.end());
                if (vec.empty()) byBitmap.erase(bi);
            }
        }
        return CGImageRetain(img);
    }
};
ScaledImageCache g_scaledImages;

void eraseScaledBitmap(Bitmap* b) { g_scaledImages.eraseBitmap(b); }

CGAffineTransform fromBase(const float b[6]) {
    return CGAffineTransformMake(b[0], b[1], b[2], b[3], b[4], b[5]);
}

void storeBase(float out[6], CGAffineTransform t) {
    out[0] = static_cast<float>(t.a);
    out[1] = static_cast<float>(t.b);
    out[2] = static_cast<float>(t.c);
    out[3] = static_cast<float>(t.d);
    out[4] = static_cast<float>(t.tx);
    out[5] = static_cast<float>(t.ty);
}

void setCGMatrix(CGContextRef cg, CGAffineTransform desired) {
    const CGAffineTransform cur = CGContextGetCTM(cg);
    const double det = cur.a * cur.d - cur.b * cur.c;
    if (std::abs(det) > 1e-12) {
        CGContextConcatCTM(cg, CGAffineTransformConcat(desired, CGAffineTransformInvert(cur)));
    }
}

void setClipRect(CGContextRef cg, const Rect& r) {
    CGContextClipToRect(cg, CGRectMake(r.x, r.y, r.w, r.h));
}

} // namespace

Canvas::Canvas(CGContextRef cg, float scale, Size size) : cg_(cg), size_(size), scale_(scale) {
    storeBase(baseCTM_, CGContextGetCTM(cg_));
    clips_.push_back({{0, 0, size.w, size.h}, false});
    CGContextSetShouldAntialias(cg_, true);
    applyMatrix();
}

Canvas::~Canvas() {
    while (!saves_.empty()) {
        if (saves_.back() == 0) {
            CGContextRestoreGState(cg_);
            saves_.pop_back();
        } else {
            popLayerNow();
        }
    }
    clips_.resize(1);
    transforms_.clear();
    current_ = Matrix::Identity();
    applyMatrix();
}

Size Canvas::targetSize() const { return size_; }
Matrix Canvas::transform() const { return current_; }

void Canvas::applyMatrix() {
    const Matrix& t = current_;
    const float det = t._11 * t._22 - t._12 * t._21;
    CGAffineTransform user;
    if (!(std::abs(det) > 1e-12f) || !std::isfinite(det) || !std::isfinite(t._31) || !std::isfinite(t._32)) {
        user = CGAffineTransformMake(1e-4, 0, 0, 1e-4,
                                     std::isfinite(t._31) ? t._31 * scale_ : 0.0,
                                     std::isfinite(t._32) ? t._32 * scale_ : 0.0);
    } else {
        user = CGAffineTransformMake(t._11 * scale_, t._12 * scale_, t._21 * scale_, t._22 * scale_,
                                     t._31 * scale_, t._32 * scale_);
    }
    setCGMatrix(cg_, CGAffineTransformConcat(user, fromBase(baseCTM_)));
}

void Canvas::setSource(const Color& c) {
    const CGFloat r = std::clamp(c.r, 0.f, 1.f), g = std::clamp(c.g, 0.f, 1.f),
                  b = std::clamp(c.b, 0.f, 1.f), a = std::clamp(c.a, 0.f, 1.f);
    CGContextSetRGBFillColor(cg_, r, g, b, a);
    CGContextSetRGBStrokeColor(cg_, r, g, b, a);
}

void Canvas::clear(const Color& c) {
    if (clips_.size() == 1 && layerDepth_ == 0) {
        if (uint8_t* ptr = static_cast<uint8_t*>(CGBitmapContextGetData(cg_))) {
            const size_t bpp = CGBitmapContextGetBitsPerPixel(cg_);
            const CGBitmapInfo info = CGBitmapContextGetBitmapInfo(cg_);
            if (bpp == 32 &&
                (info & (kCGBitmapByteOrderMask | kCGBitmapAlphaInfoMask)) ==
                    (static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                     static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst))) {
                const float a = std::clamp(c.a, 0.f, 1.f);
                const uint32_t ua = static_cast<uint32_t>(std::lround(a * 255.f));
                const uint32_t ur = static_cast<uint32_t>(std::lround(std::clamp(c.r, 0.f, 1.f) * a * 255.f));
                const uint32_t ug = static_cast<uint32_t>(std::lround(std::clamp(c.g, 0.f, 1.f) * a * 255.f));
                const uint32_t ub = static_cast<uint32_t>(std::lround(std::clamp(c.b, 0.f, 1.f) * a * 255.f));
                const uint32_t bgra = ub | (ug << 8) | (ur << 16) | (ua << 24);
                const size_t w = CGBitmapContextGetWidth(cg_);
                const size_t h = CGBitmapContextGetHeight(cg_);
                const size_t bpr = CGBitmapContextGetBytesPerRow(cg_);
                const size_t rowBytes = w * 4;
                if (bpr == rowBytes) {
                    memset_pattern4(ptr, &bgra, rowBytes * h);
                } else {
                    for (size_t y = 0; y < h; ++y) {
                        memset_pattern4(ptr + y * bpr, &bgra, rowBytes);
                    }
                }
                return;
            }
        }
    }
    CGContextSaveGState(cg_);
    setCGMatrix(cg_, fromBase(baseCTM_));
    CGContextSetBlendMode(cg_, kCGBlendModeCopy);
    setSource(c);
    CGContextFillRect(cg_, CGRectMake(0, 0, size_.w * scale_, size_.h * scale_));
    CGContextRestoreGState(cg_);
}

Color Canvas::surface() const { return translucent_ ? colors().bgBackdrop : colors().bgBase; }

void Canvas::fillSurface(const Rect& r, float opacity) {
    if (!surfaceGroups_.empty()) {
        if (r.empty() || opacity <= 0.001f) return;
        CGContextSaveGState(cg_);
        setClipRect(cg_, r);
        if (opacity >= 0.999f) {
            CGContextSetBlendMode(cg_, kCGBlendModeClear);
            CGContextFillRect(cg_, CGRectMake(r.x, r.y, r.w, r.h));
        } else {
            CGContextSetBlendMode(cg_, kCGBlendModeDestinationOut);
            CGContextSetRGBFillColor(cg_, 0, 0, 0, std::clamp(opacity, 0.f, 1.f));
            CGContextFillRect(cg_, CGRectMake(r.x, r.y, r.w, r.h));
        }
        CGContextRestoreGState(cg_);
        return;
    }
    if (!translucent_) return fillRect(r, colors().bgBase.mulAlpha(opacity));
    if (r.empty() || opacity <= 0.001f) return;
    const Color s = colors().bgBackdrop;
    CGContextSaveGState(cg_);
    setClipRect(cg_, r);
    if (opacity >= 0.999f) {
        CGContextSetBlendMode(cg_, kCGBlendModeCopy);
        setSource(s);
        CGContextFillRect(cg_, CGRectMake(r.x, r.y, r.w, r.h));
    } else {
        CGContextSetBlendMode(cg_, kCGBlendModeDestinationOut);
        CGContextSetRGBFillColor(cg_, 0, 0, 0, std::clamp(opacity, 0.f, 1.f));
        CGContextFillRect(cg_, CGRectMake(r.x, r.y, r.w, r.h));
        CGContextSetBlendMode(cg_, kCGBlendModePlusLighter);
        setSource(s.mulAlpha(opacity));
        CGContextFillRect(cg_, CGRectMake(r.x, r.y, r.w, r.h));
    }
    CGContextRestoreGState(cg_);
}

void Canvas::pushFade(const Rect& bounds, Point from, Point to, float opacityFrom, float opacityTo) {
    const Point p0 = current_.TransformPoint({bounds.x, bounds.y});
    const Point p1 = current_.TransformPoint({bounds.right(), bounds.y});
    const Point p2 = current_.TransformPoint({bounds.x, bounds.bottom()});
    const Point p3 = current_.TransformPoint({bounds.right(), bounds.bottom()});
    const float minX = std::min({p0.x, p1.x, p2.x, p3.x});
    const float minY = std::min({p0.y, p1.y, p2.y, p3.y});
    const float maxX = std::max({p0.x, p1.x, p2.x, p3.x});
    const float maxY = std::max({p0.y, p1.y, p2.y, p3.y});

    const int maxPxW = std::max(1, static_cast<int>(std::ceil(size_.w * scale_)));
    const int maxPxH = std::max(1, static_cast<int>(std::ceil(size_.h * scale_)));
    const int x0 = std::clamp(static_cast<int>(std::floor(minX * scale_)), 0, maxPxW);
    const int y0 = std::clamp(static_cast<int>(std::floor(minY * scale_)), 0, maxPxH);
    const int x1 = std::clamp(static_cast<int>(std::ceil(maxX * scale_)), x0, maxPxW);
    const int y1 = std::clamp(static_cast<int>(std::ceil(maxY * scale_)), y0, maxPxH);
    const int offW = std::max(1, x1 - x0);
    const int offH = std::max(1, y1 - y0);

    Layer layer{};
    layer.kind = 2;
    layer.from = from;
    layer.to = to;
    layer.opacityFrom = opacityFrom;
    layer.opacityTo = opacityTo;
    layer.at = current_;
    layer.prevCg = cg_;
    std::memcpy(layer.prevBaseCTM, baseCTM_, sizeof(baseCTM_));
    layer.offX = x0;
    layer.offY = y0;
    layer.offW = offW;
    layer.offH = offH;
    layer.offBuf = acquireFadeBuffer(static_cast<size_t>(offW) * static_cast<size_t>(offH) * 4);

    const CGBitmapInfo info =
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
    CGContextRef off = CGBitmapContextCreate(layer.offBuf->data(), static_cast<size_t>(offW), static_cast<size_t>(offH),
                                             8, static_cast<size_t>(offW) * 4, srgbSpace(), info);
    if (off) {
        CGContextTranslateCTM(off, -x0, y0 + offH);
        CGContextScaleCTM(off, 1.0, -1.0);
        CGContextSetShouldAntialias(off, true);
        cg_ = off;
        storeBase(baseCTM_, CGContextGetCTM(cg_));
        applyMatrix();
    } else {
        layer.kind = 1;
        layer.opacity = (opacityFrom + opacityTo) * 0.5f;
        layer.offBuf.reset();
        CGContextSaveGState(cg_);
        CGContextSetAlpha(cg_, std::clamp(layer.opacity, 0.f, 1.f));
        CGContextBeginTransparencyLayer(cg_, nullptr);
        CGContextSetAlpha(cg_, 1.0);
    }
    layers_.push_back(std::move(layer));
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::fillRect(const Rect& r, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    setSource(c);
    CGContextFillRect(cg_, CGRectMake(r.x, r.y, r.w, r.h));
}

void Canvas::fillRounded(const Rect& r, float radius, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    if (radius <= 0.01f) return fillRect(r, c);
    addRoundedPath(cg_, r, radius);
    setSource(c);
    CGContextFillPath(cg_);
}

void Canvas::fillCircle(Point p, float radius, const Color& c) {
    if (c.a <= 0.001f || radius <= 0) return;
    setSource(c);
    CGContextFillEllipseInRect(cg_, CGRectMake(p.x - radius, p.y - radius, radius * 2.f, radius * 2.f));
}

void Canvas::strokeRounded(const Rect& r, float radius, const Color& c, float width) {
    if (c.a <= 0.001f || r.empty() || width <= 0) return;
    const float inset = width * 0.5f;
    addRoundedPath(cg_, r.inset(inset), std::max(0.f, radius - inset));
    setSource(c);
    CGContextSetLineWidth(cg_, width);
    CGContextStrokePath(cg_);
}

void Canvas::strokeCircle(Point p, float radius, const Color& c, float width) {
    if (c.a <= 0.001f || width <= 0) return;
    const float rad = std::max(0.f, radius - width * 0.5f);
    setSource(c);
    CGContextSetLineWidth(cg_, width);
    CGContextStrokeEllipseInRect(cg_, CGRectMake(p.x - rad, p.y - rad, rad * 2.f, rad * 2.f));
}

void Canvas::hline(float x0, float x1, float y, const Color& c, float width) {
    const float px = 1.f / scale_;
    const float h = std::max(px, std::round(width * scale_) / scale_);
    const float yy = std::floor(y * scale_) / scale_;
    fillRect({x0, yy, x1 - x0, h}, c);
}

void Canvas::vline(float x, float y0, float y1, const Color& c, float width) {
    const float px = 1.f / scale_;
    const float w = std::max(px, std::round(width * scale_) / scale_);
    const float xx = std::floor(x * scale_) / scale_;
    fillRect({xx, y0, w, y1 - y0}, c);
}

void Canvas::line(Point a, Point b, const Color& c, float width, bool roundCaps) {
    if (c.a <= 0.001f || width <= 0) return;
    CGContextSaveGState(cg_);
    CGContextBeginPath(cg_);
    CGContextMoveToPoint(cg_, a.x, a.y);
    CGContextAddLineToPoint(cg_, b.x, b.y);
    CGContextSetLineCap(cg_, roundCaps ? kCGLineCapRound : kCGLineCapButt);
    CGContextSetLineJoin(cg_, roundCaps ? kCGLineJoinRound : kCGLineJoinMiter);
    CGContextSetLineWidth(cg_, width);
    setSource(c);
    CGContextStrokePath(cg_);
    CGContextRestoreGState(cg_);
}

void Canvas::arc(Point center, float radius, float startDeg, float sweepDeg, const Color& c, float width) {
    if (std::abs(sweepDeg) < 0.1f || c.a <= 0.001f || width <= 0) return;
    const double a0 = (startDeg - 90.0) * kPi / 180.0;
    const double a1 = (startDeg + sweepDeg - 90.0) * kPi / 180.0;
    CGContextSaveGState(cg_);
    CGContextBeginPath(cg_);
    CGContextAddArc(cg_, center.x, center.y, radius, a0, a1, sweepDeg > 0 ? 0 : 1);
    CGContextSetLineCap(cg_, kCGLineCapRound);
    CGContextSetLineJoin(cg_, kCGLineJoinRound);
    CGContextSetLineWidth(cg_, width);
    setSource(c);
    CGContextStrokePath(cg_);
    CGContextRestoreGState(cg_);
}

void Canvas::polyline(const Point* pts, size_t count, const Color& c, float width, bool closed) {
    if (count < 2 || c.a <= 0.001f || width <= 0) return;
    CGContextSaveGState(cg_);
    CGContextBeginPath(cg_);
    CGContextMoveToPoint(cg_, pts[0].x, pts[0].y);
    for (size_t i = 1; i < count; ++i) CGContextAddLineToPoint(cg_, pts[i].x, pts[i].y);
    if (closed) CGContextClosePath(cg_);
    CGContextSetLineCap(cg_, kCGLineCapRound);
    CGContextSetLineJoin(cg_, kCGLineJoinRound);
    CGContextSetLineWidth(cg_, width);
    setSource(c);
    CGContextStrokePath(cg_);
    CGContextRestoreGState(cg_);
}

namespace {

void addPathRings(CGContextRef cg, const Path& path, Point offset, float scale) {
    CGContextBeginPath(cg);
    for (const auto& ring : path.rings()) {
        if (ring.size() < 2) continue;
        CGContextMoveToPoint(cg, offset.x + ring[0].x * scale, offset.y + ring[0].y * scale);
        for (size_t i = 1; i < ring.size(); ++i) {
            CGContextAddLineToPoint(cg, offset.x + ring[i].x * scale, offset.y + ring[i].y * scale);
        }
        CGContextClosePath(cg);
    }
}

} // namespace

void Canvas::fillPath(const Path& path, Point offset, float scale, const Color& c) {
    if (c.a <= 0.001f || !(scale > 0) || path.empty()) return;
    addPathRings(cg_, path, offset, scale);
    setSource(c);
    CGContextEOFillPath(cg_);
}

void Canvas::strokePath(const Path& path, Point offset, float scale, const Color& c, float width) {
    if (c.a <= 0.001f || !(scale > 0) || width <= 0 || path.empty()) return;
    CGContextSaveGState(cg_);
    addPathRings(cg_, path, offset, scale);
    CGContextSetLineJoin(cg_, kCGLineJoinRound);
    CGContextSetLineCap(cg_, kCGLineCapRound);
    CGContextSetLineWidth(cg_, width);
    setSource(c);
    CGContextStrokePath(cg_);
    CGContextRestoreGState(cg_);
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const Color& a, const Color& b) {
    if (r.empty()) return;
    const std::pair<float, Color> stops[2] = {{0.f, a}, {1.f, b}};
    fillLinearGradient(r, from, to, stops, 2);
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to,
                                std::initializer_list<std::pair<float, Color>> stops) {
    fillLinearGradient(r, from, to, stops.begin(), stops.size());
}

void Canvas::fillLinearGradient(const Rect& r, Point from, Point to, const std::pair<float, Color>* stops,
                                size_t count) {
    if (r.empty() || !stops || count == 0) return;
    bool anyOpaque = false;
    for (size_t i = 0; i < count; ++i) {
        if (stops[i].second.a > 0.001f) {
            anyOpaque = true;
            break;
        }
    }
    if (!anyOpaque) return;

    const bool axisAligned = std::abs(current_._12) < 1e-4f && std::abs(current_._21) < 1e-4f &&
                             std::abs(baseCTM_[1]) < 1e-4f && std::abs(baseCTM_[2]) < 1e-4f &&
                             current_._11 > 1e-4f && current_._22 > 1e-4f && count <= 8;
    if (axisAligned) {
        const float dx = to.x - from.x;
        const float dy = to.y - from.y;
        const bool isVert = std::abs(dx) < 1e-3f && std::abs(dy) > 1e-3f;
        const bool isHoriz = std::abs(dy) < 1e-3f && std::abs(dx) > 1e-3f;
        if (isVert || isHoriz) {
            const double t0 = isVert ? (r.y - from.y) / static_cast<double>(dy)
                                     : (r.x - from.x) / static_cast<double>(dx);
            const double t1 = isVert ? (r.bottom() - from.y) / static_cast<double>(dy)
                                     : (r.right() - from.x) / static_cast<double>(dx);
            if ((t0 <= 0.0 && t1 <= 0.0) || (t0 >= 1.0 && t1 >= 1.0)) {
                fillRect(r, t0 <= 0.0 ? stops[0].second : stops[count - 1].second);
                return;
            }
            if (layerDepth_ == 0 && layers_.empty() && surfaceGroups_.empty() && !clips_.empty()) {
                if (uint8_t* ptr = static_cast<uint8_t*>(CGBitmapContextGetData(cg_))) {
                    const size_t bpp = CGBitmapContextGetBitsPerPixel(cg_);
                    const CGBitmapInfo info = CGBitmapContextGetBitmapInfo(cg_);
                    const size_t ctxW = CGBitmapContextGetWidth(cg_);
                    const size_t ctxH = CGBitmapContextGetHeight(cg_);
                    const size_t bpr = CGBitmapContextGetBytesPerRow(cg_);
                    if (bpp == 32 &&
                        (info & (kCGBitmapByteOrderMask | kCGBitmapAlphaInfoMask)) ==
                            (static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                             static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst)) &&
                        std::abs(baseCTM_[0] - 1.0) < 1e-4f && std::abs(baseCTM_[1]) < 1e-4f &&
                        std::abs(baseCTM_[2]) < 1e-4f && std::abs(baseCTM_[3] + 1.0) < 1e-4f &&
                        std::abs(baseCTM_[4]) < 1e-4f && std::abs(baseCTM_[5] - static_cast<float>(ctxH)) < 1e-2f) {
                        const Rect vis = r.intersect(clips_.back().r);
                        if (vis.empty()) return;
                        const int px0 = std::clamp(static_cast<int>(std::lround((vis.x * current_._11 + current_._31) * scale_)), 0, static_cast<int>(ctxW));
                        const int px1 = std::clamp(static_cast<int>(std::lround((vis.right() * current_._11 + current_._31) * scale_)), px0, static_cast<int>(ctxW));
                        const int py0 = std::clamp(static_cast<int>(std::lround((vis.y * current_._22 + current_._32) * scale_)), 0, static_cast<int>(ctxH));
                        const int py1 = std::clamp(static_cast<int>(std::lround((vis.bottom() * current_._22 + current_._32) * scale_)), py0, static_cast<int>(ctxH));
                        if (px1 <= px0 || py1 <= py0) return;

                        auto evalStop = [&](float u, uint32_t& sb, uint32_t& sg, uint32_t& sr, uint32_t& sa) {
                            u = std::clamp(u, 0.f, 1.f);
                            size_t idx = 0;
                            while (idx + 1 < count && u > std::clamp(stops[idx + 1].first, 0.f, 1.f)) ++idx;
                            Color col = stops[idx].second;
                            if (idx + 1 < count) {
                                const float u0 = std::clamp(stops[idx].first, 0.f, 1.f);
                                const float u1 = std::clamp(stops[idx + 1].first, 0.f, 1.f);
                                const float span = u1 - u0;
                                if (span > 1e-6f) {
                                    const float f = std::clamp((u - u0) / span, 0.f, 1.f);
                                    const Color& b = stops[idx + 1].second;
                                    col.r += (b.r - col.r) * f;
                                    col.g += (b.g - col.g) * f;
                                    col.b += (b.b - col.b) * f;
                                    col.a += (b.a - col.a) * f;
                                } else if (u >= u1) {
                                    col = stops[idx + 1].second;
                                }
                            }
                            const float a = std::clamp(col.a, 0.f, 1.f);
                            sa = static_cast<uint32_t>(std::lround(a * 255.f));
                            sr = static_cast<uint32_t>(std::lround(std::clamp(col.r, 0.f, 1.f) * a * 255.f));
                            sg = static_cast<uint32_t>(std::lround(std::clamp(col.g, 0.f, 1.f) * a * 255.f));
                            sb = static_cast<uint32_t>(std::lround(std::clamp(col.b, 0.f, 1.f) * a * 255.f));
                        };

                        const int countPx = px1 - px0;
                        if (isVert) {
                            const float invDy = 1.f / dy;
                            const float invScaleY = 1.f / (current_._22 * scale_);
                            const float offY = current_._32 / current_._22;
                            for (int py = py0; py < py1; ++py) {
                                const float localY = (static_cast<float>(py) + 0.5f) * invScaleY - offY;
                                uint32_t sb = 0, sg = 0, sr = 0, sa = 0;
                                evalStop((localY - from.y) * invDy, sb, sg, sr, sa);
                                if (sa == 0u) continue;
                                uint32_t* row32 = reinterpret_cast<uint32_t*>(ptr + static_cast<size_t>(py) * bpr) + px0;
                                if (sa >= 255u) {
                                    const uint32_t bgra = sb | (sg << 8) | (sr << 16) | (255u << 24);
                                    memset_pattern4(row32, &bgra, static_cast<size_t>(countPx) * 4);
                                } else {
                                    const uint32_t inv = (255u - sa) * 257u;
                                    for (int x = 0; x < countPx; ++x) {
                                        const uint32_t d = row32[x];
                                        const uint32_t db = (((d & 0xFFu) * inv + 32768u) >> 16) + sb;
                                        const uint32_t dg = ((((d >> 8) & 0xFFu) * inv + 32768u) >> 16) + sg;
                                        const uint32_t dr = ((((d >> 16) & 0xFFu) * inv + 32768u) >> 16) + sr;
                                        const uint32_t da = ((((d >> 24) & 0xFFu) * inv + 32768u) >> 16) + sa;
                                        row32[x] = (db > 255u ? 255u : db) | ((dg > 255u ? 255u : dg) << 8) |
                                                   ((dr > 255u ? 255u : dr) << 16) | ((da > 255u ? 255u : da) << 24);
                                    }
                                }
                            }
                            return;
                        }
                        struct HorizStopPx { uint32_t sb, sg, sr, sa, inv; };
                        std::vector<HorizStopPx> cols(static_cast<size_t>(countPx));
                        const float invDx = 1.f / dx;
                        const float invScaleX = 1.f / (current_._11 * scale_);
                        const float offX = current_._31 / current_._11;
                        int activeStart = countPx, activeEnd = 0;
                        for (int x = 0; x < countPx; ++x) {
                            const float localX = (static_cast<float>(px0 + x) + 0.5f) * invScaleX - offX;
                            auto& c = cols[static_cast<size_t>(x)];
                            evalStop((localX - from.x) * invDx, c.sb, c.sg, c.sr, c.sa);
                            c.inv = (255u - c.sa) * 257u;
                            if (c.sa > 0u) {
                                if (x < activeStart) activeStart = x;
                                activeEnd = x + 1;
                            }
                        }
                        if (activeStart >= activeEnd) return;
                        for (int py = py0; py < py1; ++py) {
                            uint32_t* row32 = reinterpret_cast<uint32_t*>(ptr + static_cast<size_t>(py) * bpr) + px0;
                            for (int x = activeStart; x < activeEnd; ++x) {
                                const auto& c = cols[static_cast<size_t>(x)];
                                if (c.sa == 0u) continue;
                                if (c.sa >= 255u) {
                                    row32[x] = c.sb | (c.sg << 8) | (c.sr << 16) | (255u << 24);
                                } else {
                                    const uint32_t d = row32[x];
                                    const uint32_t db = (((d & 0xFFu) * c.inv + 32768u) >> 16) + c.sb;
                                    const uint32_t dg = ((((d >> 8) & 0xFFu) * c.inv + 32768u) >> 16) + c.sg;
                                    const uint32_t dr = ((((d >> 16) & 0xFFu) * c.inv + 32768u) >> 16) + c.sr;
                                    const uint32_t da = ((((d >> 24) & 0xFFu) * c.inv + 32768u) >> 16) + c.sa;
                                    row32[x] = (db > 255u ? 255u : db) | ((dg > 255u ? 255u : dg) << 8) |
                                               ((dr > 255u ? 255u : dr) << 16) | ((da > 255u ? 255u : da) << 24);
                                }
                            }
                        }
                        return;
                    }
                }
            }
            const float axisScale = (isVert ? current_._22 : current_._11) * scale_;
            const int lenPx = std::clamp(static_cast<int>(std::ceil((isVert ? r.h : r.w) * axisScale)), 1, 4096);
            if (CGImageRef ramp = g_ramps.get(isVert, lenPx, t0, t1, stops, count)) {
                drawUprightImage(cg_, ramp, r.x, r.y, r.w, r.h, 1.f, kCGInterpolationNone);
                return;
            }
        }
    }

    CGGradientRef grad = makeGradient(stops, count);
    if (!grad) return;
    CGContextSaveGState(cg_);
    setClipRect(cg_, r);
    CGContextDrawLinearGradient(cg_, grad, CGPointMake(from.x, from.y), CGPointMake(to.x, to.y),
                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGContextRestoreGState(cg_);
    CGGradientRelease(grad);
}

void Canvas::fillRadialGradient(const Rect& r, Point c, float radius, const Color& inner, const Color& outer) {
    if (r.empty() || radius <= 0) return;
    const std::pair<float, Color> stops[2] = {{0.f, inner}, {1.f, outer}};
    CGGradientRef grad = makeGradient(stops, 2);
    if (!grad) return;
    CGContextSaveGState(cg_);
    setClipRect(cg_, r);
    CGContextDrawRadialGradient(cg_, grad, CGPointMake(c.x, c.y), 0.0, CGPointMake(c.x, c.y), radius,
                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGContextRestoreGState(cg_);
    CGGradientRelease(grad);
}

// --- text ----------------------------------------------------------------------------------------

void Canvas::drawLayout(TextLayout*, float, float, bool) {}

void Canvas::text(TextLayout* layout, float x, float y, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    x = std::round(x * scale_) / scale_;
    y = std::round(y * scale_) / scale_;
    const float mb = current_._11 * baseCTM_[1] + current_._12 * baseCTM_[3];
    const float mc = current_._21 * baseCTM_[0] + current_._22 * baseCTM_[2];
    const float md = current_._21 * baseCTM_[1] + current_._22 * baseCTM_[3];
    const bool snap = (std::abs(mb) < 1e-5f && std::abs(mc) < 1e-5f && md < 0.f);
    layout->draw(cg_, x, y, c, snap);
}

void Canvas::textUnsnapped(TextLayout* layout, Point origin, const Color& c) {
    if (!layout || c.a <= 0.001f) return;
    layout->draw(cg_, origin.x, origin.y, c, false);
}

void Canvas::textGradient(TextLayout* layout, Point origin, float x0, float x1, const Color& a, const Color& b) {
    if (!layout) return;
    layout->drawGradient(cg_, origin.x, origin.y, x0, x1, a, b);
}

void Canvas::text(Text& t, const Rect& r, const Color& c, VAlign valign) {
    if (t.empty() || r.w <= 0) return;
    auto* l = t.layout(r.w);
    if (!l) return;
    float y = r.y;
    if (valign != VAlign::Top) {
        const TextMetrics m = textMetrics(l);
        y = valign == VAlign::Center ? r.y + (r.h - m.height) * 0.5f : r.bottom() - m.height;
    }
    text(l, r.x, y, c);
}

void Canvas::text(std::wstring_view s, const TextStyle& style, const Rect& r, const Color& c, TextAlign align,
                  VAlign valign) {
    TextOptions o;
    o.align = align;
    auto l = sharedLayout(s, style, r.w, o);
    if (!l) return;
    float y = r.y;
    if (valign != VAlign::Top) {
        const TextMetrics m = textMetrics(l.Get());
        y = valign == VAlign::Center ? r.y + (r.h - m.height) * 0.5f : r.bottom() - m.height;
    }
    text(l.Get(), r.x, y, c);
}

// --- icons & images -------------------------------------------------------------------------------

void Canvas::icon(std::string_view name, const Rect& r, const Color& c) { Icons::draw(cg_, name, r, c, scale_); }

void Canvas::iconColored(std::string_view name, const Rect& r, float opacity) {
    Icons::drawColored(cg_, name, r, scale_, opacity);
}

void Canvas::iconRecolored(std::string_view name, const Rect& r, const Color& key, const Color& color) {
    Icons::drawRecolored(cg_, name, r, scale_, key, color);
}

void Canvas::image(Bitmap* bmp, const Rect& r, float radius, float opacity) {
    if (!bmp || r.empty() || opacity <= 0.001f) return;

    const bool simpleTransform =
        std::abs(current_._12) < 1e-4f && std::abs(current_._21) < 1e-4f &&
        std::abs(current_._11 - 1.f) < 1e-3f && std::abs(current_._22 - 1.f) < 1e-3f &&
        std::abs(baseCTM_[1]) < 1e-4f && std::abs(baseCTM_[2]) < 1e-4f &&
        std::abs(baseCTM_[0] - 1.0) < 1e-4f && std::abs(baseCTM_[3] + 1.0) < 1e-4f;
    if (simpleTransform) {
        const int dstW = std::max(1, static_cast<int>(std::lround(r.w * scale_)));
        const int dstH = std::max(1, static_cast<int>(std::lround(r.h * scale_)));
        const float clampedRad = std::min({radius, r.w * 0.5f, r.h * 0.5f});
        const int radQ = clampedRad > 0.5f ? static_cast<int>(std::lround(clampedRad * scale_ * 4.f)) : 0;
        if (CGImageRef cached = g_scaledImages.get(bmp, dstW, dstH, radQ)) {
            const float pxX = std::round((current_._31 + r.x) * scale_);
            const float pxY = std::round((current_._32 + r.y) * scale_);
            CGContextSaveGState(cg_);
            setCGMatrix(cg_, fromBase(baseCTM_));
            drawUprightImage(cg_, cached, pxX, pxY, static_cast<float>(dstW), static_cast<float>(dstH), opacity,
                             kCGInterpolationNone);
            CGContextRestoreGState(cg_);
            CGImageRelease(cached);
            return;
        }
    }

    CGImageRef img = bmp->cgImage();
    if (!img) return;
    const auto sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;

    const float dstAspect = r.w / r.h, srcAspect = sz.width / sz.height;
    Rect src{0, 0, sz.width, sz.height};
    if (srcAspect > dstAspect) {
        src.w = sz.height * dstAspect;
        src.x = (sz.width - src.w) * 0.5f;
    } else if (srcAspect < dstAspect) {
        src.h = sz.width / dstAspect;
        src.y = (sz.height - src.h) * 0.5f;
    }

    const float sx = r.w / src.w, sy = r.h / src.h;
    CGContextSaveGState(cg_);
    if (radius > 0.5f) {
        addRoundedPath(cg_, r, radius);
        CGContextClip(cg_);
    } else {
        setClipRect(cg_, r);
    }
    drawUprightImage(cg_, img, r.x - src.x * sx, r.y - src.y * sy, sz.width * sx, sz.height * sy, opacity,
                     kCGInterpolationLow);
    CGContextRestoreGState(cg_);
}

void Canvas::imageCircle(Bitmap* bmp, const Rect& r, float opacity) {
    if (!bmp) return;
    image(bmp, r, std::min(r.w, r.h) * 0.5f, opacity);
}

void Canvas::drawBitmap(Bitmap* bmp, const Rect& dst, float opacity, Interp interp, const Rect* src) {
    if (!bmp || dst.empty() || opacity <= 0.001f) return;
    CGImageRef img = bmp->cgImage();
    if (!img) return;
    const auto sz = bmp->GetSize();
    const Rect s = src ? *src : Rect{0, 0, sz.width, sz.height};
    if (s.w <= 0 || s.h <= 0) return;

    const float sx = dst.w / s.w, sy = dst.h / s.h;
    CGContextSaveGState(cg_);
    setClipRect(cg_, dst);
    drawUprightImage(cg_, img, dst.x - s.x * sx, dst.y - s.y * sy, sz.width * sx, sz.height * sy, opacity,
                     interpQuality(interp));
    CGContextRestoreGState(cg_);
}

void Canvas::fillTiled(const Rect& r, Bitmap* tile, float opacity) {
    if (!tile || r.empty() || opacity <= 0.001f) return;
    CGImageRef img = tile->cgImage();
    if (!img) return;
    const auto sz = tile->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;

    CGContextSaveGState(cg_);
    setClipRect(cg_, r);
    CGContextSetAlpha(cg_, std::clamp(opacity, 0.f, 1.f));
    CGContextSetInterpolationQuality(cg_, kCGInterpolationNone);
    CGContextScaleCTM(cg_, 1.0, -1.0);
    CGContextDrawTiledImage(cg_, CGRectMake(0, 0, sz.width / scale_, sz.height / scale_), img);
    CGContextRestoreGState(cg_);
}

void Canvas::skeleton(const Rect& r, float radius, double nowMs) {
    const auto& c = colors();
    fillRounded(r, radius, c.skeletonBase);
    if (nowMs < 0) return;
    float bandW = 0;
    const float wx = skeletonBand(nowMs, size_.w, &bandW);
    const Matrix& m = current_;
    const float sx = std::abs(m._11) > 1e-4f ? m._11 : 1.f;
    const float cx = (wx - m._31) / sx, half = bandW * 0.5f / sx;
    if (cx + half < r.x || cx - half > r.right()) return;
    const std::pair<float, Color> stops[3] = {
        {0.f, c.skeletonBase.withAlpha(0)},
        {0.5f, c.skeletonShine.mulAlpha(0.6f)},
        {1.f, c.skeletonBase.withAlpha(0)},
    };
    CGGradientRef grad = makeGradient(stops, 3);
    if (!grad) return;
    CGContextSaveGState(cg_);
    addRoundedPath(cg_, r, radius);
    CGContextClip(cg_);
    CGContextDrawLinearGradient(cg_, grad, CGPointMake(cx - half, r.y), CGPointMake(cx + half, r.y),
                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGContextRestoreGState(cg_);
    CGGradientRelease(grad);
}

// --- effects ---------------------------------------------------------------------------------------

void Canvas::shadow(const Rect& r, float radius, float blur, float offsetY, const Color& c) {
    if (c.a <= 0.001f || r.empty()) return;
    const int w = std::max(1, static_cast<int>(std::lround(r.w * scale_)));
    const int h = std::max(1, static_cast<int>(std::lround(r.h * scale_)));
    const int rad = static_cast<int>(std::lround(radius * scale_));
    const int bl = std::max(0, static_cast<int>(std::lround(blur * scale_)));
    const ShadowMask* mask = g_shadows.get(w, h, rad, bl);
    if (!mask || !mask->image) return;
    CGContextSaveGState(cg_);
    CGContextTranslateCTM(cg_, r.x, r.y + offsetY);
    CGContextScaleCTM(cg_, 1.0 / scale_, 1.0 / scale_);
    CGAffineTransform m = CGContextGetCTM(cg_);
    if (std::abs(m.b) < 1e-6 && std::abs(m.c) < 1e-6) {
        m.tx = std::round(m.tx);
        m.ty = std::round(m.ty);
        setCGMatrix(cg_, m);
    }
    drawUprightMask(cg_, mask->image, -mask->pad, -mask->pad, static_cast<float>(mask->sw),
                    static_cast<float>(mask->sh), c);
    CGContextRestoreGState(cg_);
}

void Canvas::blurredImage(Bitmap* bmp, const Rect& r, float blurDip, float scale, float saturation) {
    if (!bmp || r.empty()) return;
    CGImageRef srcImg = bmp->cgImage();
    if (!srcImg) return;
    const auto sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;

    const float cover = std::max(r.w / sz.width, r.h / sz.height) * scale;
    const float sigmaPx = blurDip / 3.f * scale_;
    const float factor = std::max(1.f, sigmaPx / 4.f);
    const int ww = std::max(1, static_cast<int>(std::ceil(r.w * scale_ / factor)));
    const int wh = std::max(1, static_cast<int>(std::ceil(r.h * scale_ / factor)));
    static const int hook = Device::get().addReleaseHook([] { clearBlurs(); });
    (void)hook;

    const uint32_t bmpGen = bmp->generation();
    BlurEntry* hit = nullptr;
    for (auto& e : g_blurs) {
        if (e.source.Get() == bmp && e.gen == bmpGen && e.w == ww && e.h == wh && e.cover == cover &&
            e.blur == blurDip && e.saturation == saturation && e.factor == factor) {
            hit = &e;
            break;
        }
    }

    if (!hit) {
        BlurEntry e;
        e.source = bmp;
        e.gen = bmpGen;
        e.w = ww;
        e.h = wh;
        e.cover = cover;
        e.blur = blurDip;
        e.saturation = saturation;
        e.factor = factor;

        const int stride = ww * 4;
        std::vector<uint8_t> work(static_cast<size_t>(stride) * static_cast<size_t>(wh), 0);
        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        CGContextRef wc = CGBitmapContextCreate(work.data(), static_cast<size_t>(ww), static_cast<size_t>(wh), 8,
                                                static_cast<size_t>(stride), srgbSpace(), info);
        if (!wc) return;
        CGContextTranslateCTM(wc, 0, wh);
        CGContextScaleCTM(wc, 1.0, -1.0);
        const double px = scale_ / factor;
        const double iw = sz.width * cover * px, ih = sz.height * cover * px;
        drawUprightImage(wc, srcImg, static_cast<float>((r.w * px - iw) * 0.5),
                         static_cast<float>((r.h * px - ih) * 0.5), static_cast<float>(iw), static_cast<float>(ih),
                         1.f, kCGInterpolationHigh);
        CGContextRelease(wc);

        saturateBGRA(work.data(), ww, wh, stride, saturation);
        blurBGRA(work.data(), ww, wh, stride, sigmaPx / factor);

        CFDataRef data = CFDataCreate(kCFAllocatorDefault, work.data(), static_cast<CFIndex>(work.size()));
        CGDataProviderRef prov = data ? CGDataProviderCreateWithCFData(data) : nullptr;
        if (data) CFRelease(data);
        if (prov) {
            e.result = CGImageCreate(static_cast<size_t>(ww), static_cast<size_t>(wh), 8, 32,
                                     static_cast<size_t>(stride), srgbSpace(), info, prov, nullptr, false,
                                     kCGRenderingIntentDefault);
            CGDataProviderRelease(prov);
        }
        if (!e.result) return;

        g_blurs.insert(g_blurs.begin(), std::move(e));
        while (g_blurs.size() > 4) {
            if (g_blurs.back().result) CGImageRelease(g_blurs.back().result);
            g_blurs.pop_back();
        }
        hit = &g_blurs.front();
    }

    CGContextSaveGState(cg_);
    setClipRect(cg_, r);
    drawUprightImage(cg_, hit->result, r.x, r.y, static_cast<float>(ww) * factor / scale_,
                     static_cast<float>(wh) * factor / scale_, 1.f, kCGInterpolationMedium);
    CGContextRestoreGState(cg_);
}

// --- state -------------------------------------------------------------------------------------------

void Canvas::pushClip(const Rect& r) {
    CGContextSaveGState(cg_);
    CGContextSetShouldAntialias(cg_, false);
    setClipRect(cg_, r);
    CGContextSetShouldAntialias(cg_, true);
    saves_.push_back(0);
    clips_.push_back({clips_.back().r.intersect(r), true});
    clipMatrices_.push_back(current_);
}

void Canvas::popClip() {
    if (clips_.size() <= 1 || !clips_.back().axisClip || saves_.empty() || saves_.back() != 0) return;
    CGContextRestoreGState(cg_);
    saves_.pop_back();
    clips_.pop_back();
    const bool matrixChanged = clipMatrices_.empty() ||
                               std::memcmp(&clipMatrices_.back(), &current_, sizeof(Matrix)) != 0;
    if (!clipMatrices_.empty()) clipMatrices_.pop_back();
    if (matrixChanged) applyMatrix();
}

void Canvas::pushRoundedClip(const Rect& r, float radius) {
    CGContextSaveGState(cg_);
    addRoundedPath(cg_, r, radius);
    CGContextClip(cg_);
    Layer l{};
    l.kind = 0;
    l.opacity = 1.f;
    l.at = current_;
    layers_.push_back(std::move(l));
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::popLayerNow() {
    Layer l = std::move(layers_.back());
    layers_.pop_back();
    saves_.pop_back();
    --layerDepth_;
    switch (l.kind) {
        case 0:
            CGContextRestoreGState(cg_);
            break;
        case 1:
            CGContextEndTransparencyLayer(cg_);
            CGContextRestoreGState(cg_);
            break;
        default: {
            CGContextRef off = cg_;
            cg_ = l.prevCg;
            std::memcpy(baseCTM_, l.prevBaseCTM, sizeof(baseCTM_));

            const Matrix keep = current_;
            current_ = l.at;

            bool cpuMasked = false;
            const bool axisAligned = std::abs(l.at._12) < 1e-4f && std::abs(l.at._21) < 1e-4f &&
                                     l.at._11 > 1e-4f && l.at._22 > 1e-4f;
            if (axisAligned && l.offBuf) {
                const float fromPxX = (l.at._11 * l.from.x + l.at._31) * scale_ - l.offX;
                const float fromPxY = (l.at._22 * l.from.y + l.at._32) * scale_ - l.offY;
                const float toPxX = (l.at._11 * l.to.x + l.at._31) * scale_ - l.offX;
                const float toPxY = (l.at._22 * l.to.y + l.at._32) * scale_ - l.offY;
                const bool isVert = std::abs(toPxX - fromPxX) < 0.25f && std::abs(toPxY - fromPxY) > 0.25f;
                const bool isHoriz = std::abs(toPxY - fromPxY) < 0.25f && std::abs(toPxX - fromPxX) > 0.25f;
                if (isVert) {
                    CGContextRelease(off);
                    off = nullptr;
                    const float invSpan = 1.f / (toPxY - fromPxY);
                    const float a0 = std::clamp(l.opacityFrom, 0.f, 1.f);
                    const float da = std::clamp(l.opacityTo, 0.f, 1.f) - a0;
                    uint8_t* base = l.offBuf->data();
                    const size_t rowBytes = static_cast<size_t>(l.offW) * 4;
                    for (int y = 0; y < l.offH; ++y) {
                        const float t = std::clamp((static_cast<float>(y) + 0.5f - fromPxY) * invSpan, 0.f, 1.f);
                        const uint32_t m = static_cast<uint32_t>(std::lround((a0 + da * t) * 255.f));
                        if (m >= 255u) continue;
                        uint8_t* row = base + static_cast<size_t>(y) * rowBytes;
                        if (m == 0u) {
                            std::memset(row, 0, rowBytes);
                            continue;
                        }
                        const uint32_t factor = m * 257u;
                        for (size_t i = 0; i < rowBytes; ++i) {
                            row[i] = static_cast<uint8_t>((static_cast<uint32_t>(row[i]) * factor + 32768u) >> 16);
                        }
                    }
                    cpuMasked = true;
                } else if (isHoriz) {
                    CGContextRelease(off);
                    off = nullptr;
                    const float invSpan = 1.f / (toPxX - fromPxX);
                    const float a0 = std::clamp(l.opacityFrom, 0.f, 1.f);
                    const float da = std::clamp(l.opacityTo, 0.f, 1.f) - a0;
                    std::vector<uint32_t> colFactor(static_cast<size_t>(l.offW));
                    for (int x = 0; x < l.offW; ++x) {
                        const float t = std::clamp((static_cast<float>(x) + 0.5f - fromPxX) * invSpan, 0.f, 1.f);
                        const uint32_t m = static_cast<uint32_t>(std::lround((a0 + da * t) * 255.f));
                        colFactor[static_cast<size_t>(x)] = m >= 255u ? 0xFFFFFFFFu : m * 257u;
                    }
                    uint8_t* base = l.offBuf->data();
                    const size_t rowBytes = static_cast<size_t>(l.offW) * 4;
                    for (int y = 0; y < l.offH; ++y) {
                        uint8_t* row = base + static_cast<size_t>(y) * rowBytes;
                        for (int x = 0; x < l.offW; ++x) {
                            const uint32_t factor = colFactor[static_cast<size_t>(x)];
                            if (factor == 0xFFFFFFFFu) continue;
                            uint8_t* px = row + static_cast<size_t>(x) * 4;
                            if (factor == 0u) {
                                px[0] = px[1] = px[2] = px[3] = 0;
                            } else {
                                px[0] = static_cast<uint8_t>((static_cast<uint32_t>(px[0]) * factor + 32768u) >> 16);
                                px[1] = static_cast<uint8_t>((static_cast<uint32_t>(px[1]) * factor + 32768u) >> 16);
                                px[2] = static_cast<uint8_t>((static_cast<uint32_t>(px[2]) * factor + 32768u) >> 16);
                                px[3] = static_cast<uint8_t>((static_cast<uint32_t>(px[3]) * factor + 32768u) >> 16);
                            }
                        }
                    }
                    cpuMasked = true;
                }
            }

            if (!cpuMasked && off) {
                const CGAffineTransform offDesired = CGAffineTransformConcat(
                    CGAffineTransformMake(current_._11 * scale_, current_._12 * scale_, current_._21 * scale_,
                                          current_._22 * scale_, current_._31 * scale_, current_._32 * scale_),
                    CGAffineTransformMake(1.0, 0.0, 0.0, -1.0, -l.offX, l.offY + l.offH));
                setCGMatrix(off, offDesired);
                const std::pair<float, Color> maskStops[2] = {
                    {0.f, Color{0, 0, 0, std::clamp(l.opacityFrom, 0.f, 1.f)}},
                    {1.f, Color{0, 0, 0, std::clamp(l.opacityTo, 0.f, 1.f)}},
                };
                if (CGGradientRef maskGrad = makeGradient(maskStops, 2)) {
                    CGContextSetBlendMode(off, kCGBlendModeDestinationIn);
                    CGContextDrawLinearGradient(off, maskGrad, CGPointMake(l.from.x, l.from.y),
                                                CGPointMake(l.to.x, l.to.y),
                                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
                    CGGradientRelease(maskGrad);
                }
                CGContextRelease(off);
                off = nullptr;
            }

            CGImageRef img = nullptr;
            if (l.offBuf) {
                const size_t bytes = static_cast<size_t>(l.offW) * static_cast<size_t>(l.offH) * 4;
                if (l.offBuf->size() >= bytes) {
                    const uint8_t* ptr = l.offBuf->data();
                    auto* holder = new FadeHolder{std::move(l.offBuf)};
                    CGDataProviderRef prov = CGDataProviderCreateWithData(holder, ptr, bytes, &releaseFadeData);
                    if (prov) {
                        const CGBitmapInfo info =
                            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
                        img = CGImageCreate(static_cast<size_t>(l.offW), static_cast<size_t>(l.offH), 8, 32,
                                            static_cast<size_t>(l.offW) * 4, srgbSpace(), info, prov, nullptr, false,
                                            kCGRenderingIntentDefault);
                        CGDataProviderRelease(prov);
                    } else {
                        releaseFadeBuffer(std::move(holder->buf));
                        delete holder;
                    }
                }
            }
            if (l.offBuf) releaseFadeBuffer(std::move(l.offBuf));
            current_ = keep;

            if (img) {
                CGContextSaveGState(cg_);
                setCGMatrix(cg_, fromBase(baseCTM_));
                drawUprightImage(cg_, img, static_cast<float>(l.offX), static_cast<float>(l.offY),
                                 static_cast<float>(l.offW), static_cast<float>(l.offH), 1.f, kCGInterpolationNone);
                CGContextRestoreGState(cg_);
                CGImageRelease(img);
            }
            break;
        }
    }
    applyMatrix();
}

void Canvas::popLayer() {
    if (layerDepth_ <= 0 || layers_.empty() || saves_.empty() || saves_.back() != 1) return;
    if (!surfaceGroups_.empty() && surfaceGroups_.back() == layerDepth_) surfaceGroups_.pop_back();
    popLayerNow();
}

void Canvas::pushSurfaceGroup(float opacity) {
    pushOpacity(opacity);
    surfaceGroups_.push_back(layerDepth_);
}

void Canvas::pushOpacity(float opacity) {
    CGContextSaveGState(cg_);
    Layer l{};
    l.opacity = opacity;
    l.at = current_;
    if (opacity >= 0.999f) {
        l.kind = 0;
    } else {
        CGContextSetAlpha(cg_, std::clamp(opacity, 0.f, 1.f));
        CGContextBeginTransparencyLayer(cg_, nullptr);
        CGContextSetAlpha(cg_, 1.0);
        l.kind = 1;
    }
    layers_.push_back(std::move(l));
    saves_.push_back(1);
    ++layerDepth_;
}

void Canvas::pushTransform(const Matrix& m) {
    transforms_.push_back(current_);
    current_ = m * current_;
    applyMatrix();
    Matrix inv = m;
    Rect vis = clips_.back().r;
    if (inv.Invert()) {
        const Point a = inv.TransformPoint({vis.x, vis.y});
        const Point b = inv.TransformPoint({vis.right(), vis.bottom()});
        vis = {std::min(a.x, b.x), std::min(a.y, b.y), std::abs(b.x - a.x), std::abs(b.y - a.y)};
    }
    clips_.push_back({vis, false});
}

void Canvas::popTransform() {
    if (transforms_.empty() || clips_.back().axisClip) return;
    current_ = transforms_.back();
    transforms_.pop_back();
    clips_.pop_back();
    applyMatrix();
}

void Canvas::pushScale(float s, Point c) { pushTransform(Matrix::Scale(s, s, c)); }

// ---- Offscreen ----------------------------------------------------------------------------------------------------

struct Offscreen::Impl {
    std::vector<uint8_t> pixels;
    int stride = 0;
    CGContextRef cg = nullptr;
    std::unique_ptr<Canvas> canvas;
    BitmapPtr bitmap;
};

Offscreen::Offscreen(int widthPx, int heightPx, float scale)
    : impl_(std::make_unique<Impl>()), w_(std::max(0, widthPx)), h_(std::max(0, heightPx)), scale_(scale) {}

Offscreen::~Offscreen() {
    if (impl_->canvas) end();
    if (impl_->cg) {
        CGContextRelease(impl_->cg);
        impl_->cg = nullptr;
    }
}

Canvas* Offscreen::begin() {
    if (w_ <= 0 || h_ <= 0) return nullptr;
    if (impl_->canvas) end();
    impl_->bitmap.Reset();
    impl_->stride = w_ * 4;
    const size_t bytes = static_cast<size_t>(impl_->stride) * static_cast<size_t>(h_);
    if (impl_->pixels.size() != bytes) impl_->pixels.assign(bytes, 0);
    else std::fill(impl_->pixels.begin(), impl_->pixels.end(), 0);

    const CGBitmapInfo info =
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
    impl_->cg = CGBitmapContextCreate(impl_->pixels.data(), static_cast<size_t>(w_), static_cast<size_t>(h_), 8,
                                      static_cast<size_t>(impl_->stride), srgbSpace(), info);
    if (!impl_->cg) return nullptr;
    CGContextTranslateCTM(impl_->cg, 0, h_);
    CGContextScaleCTM(impl_->cg, 1.0, -1.0);
    impl_->canvas = std::make_unique<Canvas>(impl_->cg, scale_, Size{w_ / scale_, h_ / scale_});
    return impl_->canvas.get();
}

bool Offscreen::end() {
    if (!impl_->canvas) return false;
    impl_->canvas.reset();
    CGContextFlush(impl_->cg);
    CGContextRelease(impl_->cg);
    impl_->cg = nullptr;
    impl_->bitmap = createBitmap(impl_->pixels.data(), w_, h_, impl_->stride);
    return impl_->bitmap != nullptr;
}

BitmapPtr Offscreen::bitmap() const { return impl_->bitmap; }

bool Offscreen::pixels(Pixels& out) const {
    if (impl_->pixels.empty() || impl_->canvas) return false;
    out.width = w_;
    out.height = h_;
    out.stride = impl_->stride;
    out.bgra = impl_->pixels;
    return true;
}

} // namespace st::gfx
