#include "app/PlaylistEditing.h"

#include "app/CatalogJson.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#elif defined(__APPLE__) && defined(ST_NATIVE_MAC)
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#else
#include <gdk-pixbuf/gdk-pixbuf.h>   // GTK's image loader (JPEG, PNG, GIF, BMP; WebP with its loader installed)
#endif

#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iterator>

#ifdef _WIN32
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace st::app::pledit {

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif
namespace fs = std::filesystem;

// ---- Reordering ------------------------------------------------------------------------------------------------

namespace {
std::vector<char> pickedMask(int count, const std::vector<int>& picked) {
    std::vector<char> mask(static_cast<size_t>(std::max(count, 0)), 0);
    for (int i : picked)
        if (i >= 0 && i < count) mask[static_cast<size_t>(i)] = 1;
    return mask;
}
} // namespace

std::vector<int> moveOrder(int count, const std::vector<int>& picked, int insertBefore) {
    count = std::max(count, 0);
    insertBefore = std::clamp(insertBefore, 0, count);
    const auto mask = pickedMask(count, picked);
    std::vector<int> out;
    out.reserve(static_cast<size_t>(count));
    for (int i = 0; i < insertBefore; ++i)
        if (!mask[static_cast<size_t>(i)]) out.push_back(i);
    for (int i = 0; i < count; ++i)
        if (mask[static_cast<size_t>(i)]) out.push_back(i);
    for (int i = insertBefore; i < count; ++i)
        if (!mask[static_cast<size_t>(i)]) out.push_back(i);
    return out;
}

bool isIdentity(const std::vector<int>& order) {
    for (size_t i = 0; i < order.size(); ++i)
        if (order[i] != static_cast<int>(i)) return false;
    return true;
}

std::vector<int> newPositions(const std::vector<int>& order, const std::vector<int>& picked) {
    const int count = static_cast<int>(order.size());
    const auto mask = pickedMask(count, picked);
    std::vector<int> out;
    for (int k = 0; k < count; ++k)
        if (order[static_cast<size_t>(k)] >= 0 && order[static_cast<size_t>(k)] < count &&
            mask[static_cast<size_t>(order[static_cast<size_t>(k)])])
            out.push_back(k);
    return out;
}

Anchor moveAnchor(int count, const std::vector<int>& picked, int insertBefore) {
    count = std::max(count, 0);
    insertBefore = std::clamp(insertBefore, 0, count);
    const auto mask = pickedMask(count, picked);
    for (int i = insertBefore; i < count; ++i)
        if (!mask[static_cast<size_t>(i)]) return {Anchor::Kind::Before, i};
    for (int i = insertBefore - 1; i >= 0; --i)
        if (!mask[static_cast<size_t>(i)]) return {Anchor::Kind::After, i};
    return {};
}

std::vector<Run> restoreRuns(int count, const std::vector<int>& removed) {
    count = std::max(count, 0);
    const auto mask = pickedMask(count, removed);
    std::vector<Run> out;
    for (int i = 0; i < count;) {
        if (!mask[static_cast<size_t>(i)]) {
            ++i;
            continue;
        }
        Run run;
        const int first = i;
        while (i < count && mask[static_cast<size_t>(i)]) run.rows.push_back(i++);
        if (i < count) run.anchor = {Anchor::Kind::Before, i};   // the row right after the run stayed
        else if (first > 0) run.anchor = {Anchor::Kind::After, first - 1};
        out.push_back(std::move(run));
    }
    return out;
}

// ---- Cover images ----------------------------------------------------------------------------------------------

#ifdef _WIN32
namespace {

// COM for the calling thread (MTA); a thread that already has COM keeps it (and we don't uninitialize it).
struct ComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

ComPtr<IWICImagingFactory> factory() {
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    return wic;
}

ComPtr<IWICBitmapFrameDecode> decodeFirstFrame(IWICImagingFactory* wic, const uint8_t* data, size_t size) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (!data || size == 0 || size > 0xFFFFFFFFu || FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size))) ||
        FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)))
        return nullptr;
    return frame;
}

// The EXIF orientation of a photo (JPEG / TIFF / HEIF metadata) as the transform that shows it upright.
WICBitmapTransformOptions uprightTransform(IWICBitmapFrameDecode* frame) {
    ComPtr<IWICMetadataQueryReader> reader;
    if (FAILED(frame->GetMetadataQueryReader(&reader))) return WICBitmapTransformRotate0;
    int orientation = 1;
    for (const wchar_t* q : {L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}"}) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(reader->GetMetadataByName(q, &v)) && v.vt == VT_UI2) orientation = v.uiVal;
        PropVariantClear(&v);
        if (orientation != 1) break;
    }
    switch (orientation) {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    case 5: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
    }
}

// The centered square of `frame`, `side` pixels, upright, as 24-bit BGR (transparency over black, like the dark
// placeholder it replaces).
ComPtr<IWICBitmap> squareBitmap(IWICImagingFactory* wic, IWICBitmapFrameDecode* frame, int side) {
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return nullptr;
    const UINT s = std::min(w, h);
    const WICRect crop{static_cast<INT>((w - s) / 2), static_cast<INT>((h - s) / 2), static_cast<INT>(s), static_cast<INT>(s)};
    ComPtr<IWICBitmapClipper> clipper;
    if (FAILED(wic->CreateBitmapClipper(&clipper)) || FAILED(clipper->Initialize(frame, &crop))) return nullptr;
    ComPtr<IWICBitmapSource> src = clipper;
    const UINT out = std::min(s, static_cast<UINT>(std::max(side, 1)));
    if (out != s) {
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(src.Get(), out, out, WICBitmapInterpolationModeHighQualityCubic)))
            return nullptr;
        src = scaler;
    }
    if (const auto t = uprightTransform(frame); t != WICBitmapTransformRotate0) {
        ComPtr<IWICBitmapFlipRotator> rot;
        if (SUCCEEDED(wic->CreateBitmapFlipRotator(&rot)) && SUCCEEDED(rot->Initialize(src.Get(), t))) src = rot;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return nullptr;
    // Premultiplied color without its alpha = the image composed over black.
    std::vector<BYTE> bgra(static_cast<size_t>(out) * out * 4);
    if (FAILED(conv->CopyPixels(nullptr, out * 4, static_cast<UINT>(bgra.size()), bgra.data()))) return nullptr;
    std::vector<BYTE> bgr(static_cast<size_t>(out) * out * 3);
    for (size_t i = 0, j = 0; i < bgra.size(); i += 4, j += 3) {
        bgr[j] = bgra[i];
        bgr[j + 1] = bgra[i + 1];
        bgr[j + 2] = bgra[i + 2];
    }
    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateBitmapFromMemory(out, out, GUID_WICPixelFormat24bppBGR, out * 3, static_cast<UINT>(bgr.size()),
                                           bgr.data(), &bmp)))
        return nullptr;
    return bmp;
}

std::vector<uint8_t> encodeJpeg(IWICImagingFactory* wic, IWICBitmapSource* src, float quality) {
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return {};
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(&frame, &props)))
        return {};
    PROPBAG2 opt{};
    opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_R4;
    v.fltVal = quality;
    props->Write(1, &opt, &v);
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->Initialize(props.Get())) || FAILED(frame->SetSize(w, h)) || FAILED(frame->SetPixelFormat(&fmt)) ||
        FAILED(frame->WriteSource(src, nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return {};
    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart > 64u * 1024 * 1024) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG read = 0;
    const LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)) ||
        FAILED(stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read)) || read != bytes.size())
        return {};
    return bytes;
}

} // namespace

Cover squareJpeg(const uint8_t* data, size_t size, int maxSide, size_t maxBytes) {
    ComScope com;
    const auto wic = factory();
    if (!wic) return {};
    const auto frame = decodeFirstFrame(wic.Get(), data, size);
    if (!frame) return {};
    // Quality steps down first (a photo fits at the first or second step); a noisy image also gets smaller.
    for (int side = std::max(maxSide, 1);; side = side * 4 / 5) {
        const auto bmp = squareBitmap(wic.Get(), frame.Get(), side);
        if (!bmp) return {};
        UINT w = 0, h = 0;
        bmp->GetSize(&w, &h);
        for (const float q : {0.9f, 0.82f, 0.74f, 0.65f, 0.55f}) {
            auto jpeg = encodeJpeg(wic.Get(), bmp.Get(), q);
            if (jpeg.empty()) return {};
            if (jpeg.size() <= maxBytes) return {std::move(jpeg), static_cast<int>(w)};
        }
        if (side <= 64) return {};
    }
}
#elif defined(__APPLE__) && defined(ST_NATIVE_MAC)
namespace {

template <class T>
struct CfRef {
    T p = nullptr;
    CfRef() = default;
    explicit CfRef(T v) : p(v) {}
    ~CfRef() {
        if (p) CFRelease(p);
    }
    CfRef(const CfRef&) = delete;
    CfRef& operator=(const CfRef&) = delete;
    CfRef(CfRef&& o) noexcept : p(o.p) { o.p = nullptr; }
    CfRef& operator=(CfRef&& o) noexcept {
        if (this != &o) {
            if (p) CFRelease(p);
            p = o.p;
            o.p = nullptr;
        }
        return *this;
    }
    explicit operator bool() const { return p != nullptr; }
};

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

CfRef<CGImageRef> decodeImage(const uint8_t* data, size_t size, bool upright) {
    if (!data || size == 0 || size > 0x7FFFFFFFu) return {};
    CfRef<CFDataRef> cfData(CFDataCreateWithBytesNoCopy(
        kCFAllocatorDefault, data, static_cast<CFIndex>(size), kCFAllocatorNull));
    if (!cfData) return {};
    CfRef<CGImageSourceRef> src(CGImageSourceCreateWithData(cfData.p, nullptr));
    if (!src || CGImageSourceGetCount(src.p) == 0) return {};

    if (!upright) {
        return CfRef<CGImageRef>(CGImageSourceCreateImageAtIndex(src.p, 0, nullptr));
    }

    int64_t rawW = 0, rawH = 0;
    if (CfRef<CFDictionaryRef> props{CGImageSourceCopyPropertiesAtIndex(src.p, 0, nullptr)}) {
        if (auto n = static_cast<CFNumberRef>(CFDictionaryGetValue(props.p, kCGImagePropertyPixelWidth)))
            CFNumberGetValue(n, kCFNumberSInt64Type, &rawW);
        if (auto n = static_cast<CFNumberRef>(CFDictionaryGetValue(props.p, kCGImagePropertyPixelHeight)))
            CFNumberGetValue(n, kCFNumberSInt64Type, &rawH);
    }
    const int64_t maxDim = std::max<int64_t>({rawW, rawH, 1});
    CfRef<CFNumberRef> maxNum(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &maxDim));
    const void* keys[] = {
        kCGImageSourceCreateThumbnailFromImageAlways,
        kCGImageSourceCreateThumbnailWithTransform,
        kCGImageSourceShouldCacheImmediately,
        kCGImageSourceThumbnailMaxPixelSize,
    };
    const void* vals[] = {
        kCFBooleanTrue,
        kCFBooleanTrue,
        kCFBooleanTrue,
        maxNum.p,
    };
    CfRef<CFDictionaryRef> opts(CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, (rawW > 0 && rawH > 0) ? 4 : 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    CfRef<CGImageRef> img(CGImageSourceCreateThumbnailAtIndex(src.p, 0, opts.p));
    if (!img) img = CfRef<CGImageRef>(CGImageSourceCreateImageAtIndex(src.p, 0, nullptr));
    return img;
}

CfRef<CGImageRef> squareImage(CGImageRef cropped, size_t side) {
    const size_t out = std::max<size_t>(side, 1);
    const CGBitmapInfo info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big) |
                              static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast);
    CfRef<CGContextRef> ctx(CGBitmapContextCreate(nullptr, out, out, 8, out * 4, srgbSpace(), info));
    if (!ctx) return {};
    const CGRect bounds = CGRectMake(0, 0, static_cast<CGFloat>(out), static_cast<CGFloat>(out));
    CGContextSetRGBFillColor(ctx.p, 0, 0, 0, 1);
    CGContextFillRect(ctx.p, bounds);
    CGContextSetInterpolationQuality(ctx.p, kCGInterpolationHigh);
    CGContextDrawImage(ctx.p, bounds, cropped);
    return CfRef<CGImageRef>(CGBitmapContextCreateImage(ctx.p));
}

std::vector<uint8_t> encodeJpeg(CGImageRef img, float quality) {
    CfRef<CFMutableDataRef> buf(CFDataCreateMutable(kCFAllocatorDefault, 0));
    if (!buf) return {};
    CfRef<CGImageDestinationRef> dst(CGImageDestinationCreateWithData(buf.p, CFSTR("public.jpeg"), 1, nullptr));
    if (!dst) return {};
    CfRef<CFNumberRef> qNum(CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &quality));
    const void* key = kCGImageDestinationLossyCompressionQuality;
    const void* val = qNum.p;
    CfRef<CFDictionaryRef> opts(CFDictionaryCreate(
        kCFAllocatorDefault, &key, &val, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    CGImageDestinationAddImage(dst.p, img, opts.p);
    if (!CGImageDestinationFinalize(dst.p)) return {};
    const CFIndex len = CFDataGetLength(buf.p);
    const UInt8* ptr = CFDataGetBytePtr(buf.p);
    if (!ptr || len <= 0) return {};
    return std::vector<uint8_t>(ptr, ptr + len);
}

} // namespace

Cover squareJpeg(const uint8_t* data, size_t size, int maxSide, size_t maxBytes) {
    const auto img = decodeImage(data, size, true);
    if (!img) return {};
    const size_t w = CGImageGetWidth(img.p);
    const size_t h = CGImageGetHeight(img.p);
    if (w == 0 || h == 0) return {};
    const size_t s = std::min(w, h);
    const CGRect cropRect = CGRectMake(
        static_cast<CGFloat>((w - s) / 2), static_cast<CGFloat>((h - s) / 2),
        static_cast<CGFloat>(s), static_cast<CGFloat>(s));
    const CfRef<CGImageRef> cropped(CGImageCreateWithImageInRect(img.p, cropRect));
    if (!cropped) return {};
    for (int side = std::max(maxSide, 1);; side = side * 4 / 5) {
        const size_t out = std::min(s, static_cast<size_t>(std::max(side, 1)));
        const auto sq = squareImage(cropped.p, out);
        if (!sq) return {};
        for (const float q : {0.9f, 0.82f, 0.74f, 0.65f, 0.55f}) {
            auto jpeg = encodeJpeg(sq.p, q);
            if (jpeg.empty()) return {};
            if (jpeg.size() <= maxBytes) return {std::move(jpeg), static_cast<int>(out)};
        }
        if (side <= 64) return {};
    }
}
#else
namespace {

// The image decoded with its EXIF orientation applied (upright), nullptr when GdkPixbuf can't read it.
GdkPixbuf* decode(const uint8_t* data, size_t size, bool upright) {
    if (!data || size == 0) return nullptr;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    GError* err = nullptr;
    bool ok = gdk_pixbuf_loader_write(loader, data, size, &err);
    g_clear_error(&err);
    ok = gdk_pixbuf_loader_close(loader, &err) && ok;   // closed in every case (a loader must be)
    g_clear_error(&err);
    GdkPixbuf* pb = ok ? gdk_pixbuf_loader_get_pixbuf(loader) : nullptr;   // owned by the loader
    GdkPixbuf* out = !pb ? nullptr : upright ? gdk_pixbuf_apply_embedded_orientation(pb) : GDK_PIXBUF(g_object_ref(pb));
    g_object_unref(loader);
    return out;
}

// The centered square of `src`, `side` pixels at most, composed over black (like the dark placeholder it replaces), as
// RGB without alpha.
GdkPixbuf* squarePixbuf(GdkPixbuf* src, int side) {
    const int w = gdk_pixbuf_get_width(src), h = gdk_pixbuf_get_height(src);
    if (w <= 0 || h <= 0) return nullptr;
    const int s = std::min(w, h);
    GdkPixbuf* crop = gdk_pixbuf_new_subpixbuf(src, (w - s) / 2, (h - s) / 2, s, s);   // shares the pixels
    if (!crop) return nullptr;
    const int out = std::min(s, std::max(side, 1));
    GdkPixbuf* rgb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, out, out);
    if (rgb) {
        gdk_pixbuf_fill(rgb, 0x000000ff);
        const double scale = static_cast<double>(out) / s;
        gdk_pixbuf_composite(crop, rgb, 0, 0, out, out, 0, 0, scale, scale, GDK_INTERP_BILINEAR, 255);
    }
    g_object_unref(crop);
    return rgb;
}

std::vector<uint8_t> encodeJpeg(GdkPixbuf* pb, float quality) {
    gchar* buf = nullptr;
    gsize len = 0;
    GError* err = nullptr;
    const std::string q = std::to_string(std::clamp(static_cast<int>(quality * 100.f + 0.5f), 1, 100));
    if (!gdk_pixbuf_save_to_buffer(pb, &buf, &len, "jpeg", &err, "quality", q.c_str(), nullptr)) {
        g_clear_error(&err);
        return {};
    }
    std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(buf), reinterpret_cast<const uint8_t*>(buf) + len);
    g_free(buf);
    return bytes;
}

} // namespace

Cover squareJpeg(const uint8_t* data, size_t size, int maxSide, size_t maxBytes) {
    GdkPixbuf* src = decode(data, size, true);
    if (!src) return {};
    Cover result;
    // Quality steps down first (a photo fits at the first or second step); a noisy image also gets smaller.
    for (int side = std::max(maxSide, 1);; side = side * 4 / 5) {
        GdkPixbuf* sq = squarePixbuf(src, side);
        if (!sq) break;
        const int w = gdk_pixbuf_get_width(sq);
        bool stop = false;
        for (const float q : {0.9f, 0.82f, 0.74f, 0.65f, 0.55f}) {
            auto jpeg = encodeJpeg(sq, q);
            if (jpeg.empty()) {
                stop = true;
                break;
            }
            if (jpeg.size() <= maxBytes) {
                result = {std::move(jpeg), w};
                stop = true;
                break;
            }
        }
        g_object_unref(sq);
        if (stop || side <= 64) break;
    }
    g_object_unref(src);
    return result;
}
#endif

Cover squareJpeg(const fs::path& file, int maxSide, size_t maxBytes) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return {};
    f.seekg(0, std::ios::end);
    const auto len = static_cast<long long>(f.tellg());
    if (len <= 0 || len > 64ll * 1024 * 1024) return {};   // no picture we'd take is that big
    f.seekg(0);
    std::vector<uint8_t> bytes(static_cast<size_t>(len));
    if (!f.read(reinterpret_cast<char*>(bytes.data()), len)) return {};
    return squareJpeg(bytes.data(), bytes.size(), maxSide, maxBytes);
}

std::pair<int, int> imageSize(const uint8_t* data, size_t size) {
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    const auto img = decodeImage(data, size, false);   // the stored frame's size, as WIC's GetSize
    if (!img) return {0, 0};
    return {static_cast<int>(CGImageGetWidth(img.p)), static_cast<int>(CGImageGetHeight(img.p))};
#elif !defined(_WIN32)
    GdkPixbuf* pb = decode(data, size, false);   // the stored frame's size, as WIC's GetSize
    if (!pb) return {0, 0};
    const std::pair<int, int> wh{gdk_pixbuf_get_width(pb), gdk_pixbuf_get_height(pb)};
    g_object_unref(pb);
    return wh;
#else
    ComScope com;
    const auto wic = factory();
    if (!wic) return {0, 0};
    const auto frame = decodeFirstFrame(wic.Get(), data, size);
    UINT w = 0, h = 0;
    if (!frame || FAILED(frame->GetSize(&w, &h))) return {0, 0};
    return {static_cast<int>(w), static_cast<int>(h)};
#endif
}

// ---- Local playlists -------------------------------------------------------------------------------------------

nlohmann::json toJson(const LocalPlaylist& p) {
    nlohmann::json tracks = nlohmann::json::array();
    for (const auto& t : p.tracks) tracks.push_back(app::toJson(t));
    nlohmann::json j{{"id", p.meta.id}, {"n", p.meta.name}, {"desc", p.meta.description}, {"c", p.meta.createdAt},
                     {"tracks", std::move(tracks)}};
    if (!p.cover.empty()) j["cover"] = toUtf8(p.cover);
    return j;
}

bool fromJson(const nlohmann::json& j, LocalPlaylist& out) {
    out = {};
    if (!j.is_object()) return false;
    out.meta.id = j.value("id", "");
    if (out.meta.id.empty()) return false;
    out.meta.name = j.value("n", "");
    out.meta.description = j.value("desc", "");
    out.meta.createdAt = j.value("c", int64_t{0});
    out.cover = toWide(j.value("cover", ""));
    if (auto t = j.find("tracks"); t != j.end() && t->is_array())
        for (const auto& x : *t) out.tracks.push_back(trackFromJson(x));
    return true;
}

std::wstring saveCover(const fs::path& dir, const std::string& playlistId, const std::vector<uint8_t>& jpeg) {
    if (jpeg.empty() || playlistId.empty()) return {};
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::wstring name;
    for (const char c : playlistId)   // "local:0123abcd" -> "local-0123abcd"
        name += (std::isalnum(static_cast<unsigned char>(c)) ? static_cast<wchar_t>(c) : L'-');
    static std::atomic<unsigned> seq{0};
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    const fs::path file = dir / (name + L"-" + std::to_wstring(ms) + L"-" + std::to_wstring(seq++) + L".jpg");
    fs::path tmp = file;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
        if (!f) {
            f.close();
            fs::remove(tmp, ec);
            return {};
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return {};
    }
    return file.wstring();
}

void deleteCover(const fs::path& dir, const std::wstring& file) {
    if (file.empty()) return;
    std::error_code ec;
    const fs::path p(file);
    if (!fs::equivalent(p.parent_path(), dir, ec) || ec) return;
    fs::remove(p, ec);
}

} // namespace st::app::pledit
