#include "gfx/ImageDecode.h"

#include "gfx/Device.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace st::gfx::detail {

Decoded decodeImage(const std::string& bytes, int targetWidth, uint64_t maxPixels) {
    auto* wic = Device::get().wic();
    ComPtr<IWICStream> stream;
    wic->CreateStream(&stream);
    if (FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())),
                                            static_cast<DWORD>(bytes.size()))))
        throw std::runtime_error("WIC stream");
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
        throw std::runtime_error("unsupported image format");
    ComPtr<IWICBitmapFrameDecode> frame;
    decoder->GetFrame(0, &frame);
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (!w || !h) throw std::runtime_error("empty image");
    if (static_cast<uint64_t>(w) * h > maxPixels) throw std::runtime_error("image too large");

    ComPtr<IWICBitmapSource> source = frame;
    if (static_cast<int>(w) > targetWidth) {   // never upscale
        const UINT tw = static_cast<UINT>(targetWidth);
        const UINT th = std::max(1u, static_cast<UINT>(std::lround(static_cast<double>(h) * tw / w)));
        ComPtr<IWICBitmapScaler> scaler;
        wic->CreateBitmapScaler(&scaler);
        scaler->Initialize(frame.Get(), tw, th, WICBitmapInterpolationModeHighQualityCubic);
        source = scaler;
        w = tw;
        h = th;
    }
    ComPtr<IWICFormatConverter> conv;
    wic->CreateFormatConverter(&conv);
    if (FAILED(conv->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeMedianCut)))
        throw std::runtime_error("pixel format conversion");

    Decoded d;
    d.width = w;
    d.height = h;
    d.stride = w * 4;
    d.pixels.resize(static_cast<size_t>(d.stride) * h);
    if (FAILED(conv->CopyPixels(nullptr, d.stride, static_cast<UINT>(d.pixels.size()), d.pixels.data())))
        throw std::runtime_error("CopyPixels");
    return d;
}

} // namespace st::gfx::detail
