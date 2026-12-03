#include "gfx/Bitmap.h"

#include "gfx/Device.h"

#include <objidl.h>
#include <wincodec.h>

namespace st::gfx {

BitmapPtr createBitmap(const uint8_t* bgra, int width, int height, int stride) {
    auto& dev = Device::get();
    dev.ensure();
    auto* dc = dev.resourceContext();
    if (!dc || width <= 0 || height <= 0) return nullptr;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> bmp;
    if (HRESULT hr = dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)), bgra,
                                      static_cast<UINT32>(stride), &props, &bmp);
        FAILED(hr)) {
        dev.lost(hr);
        return nullptr;
    }
    return bmp;
}

void updateBitmap(Bitmap* b, const uint8_t* bgra, int stride) {
    if (b && bgra) b->CopyFromMemory(nullptr, bgra, static_cast<UINT32>(stride));
}

namespace {

bool encodeTo(IStream* stream, const Pixels& px, bool opaque) {
    auto* wic = Device::get().wic();
    if (!wic || px.empty() || px.bgra.size() < static_cast<size_t>(px.stride) * px.height) return false;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(enc->Initialize(stream, WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&frame, nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(static_cast<UINT>(px.width), static_cast<UINT>(px.height))))
        return false;
    WICPixelFormatGUID pf = opaque ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;
    if (opaque) {
        if (pf != GUID_WICPixelFormat24bppBGR) return false;
        const UINT stride = (static_cast<UINT>(px.width) * 3 + 3) & ~3u;
        std::vector<uint8_t> rgb(static_cast<size_t>(stride) * px.height);
        for (int y = 0; y < px.height; ++y) {
            const uint8_t* s = px.bgra.data() + static_cast<size_t>(y) * px.stride;
            uint8_t* d = rgb.data() + static_cast<size_t>(y) * stride;
            for (int x = 0; x < px.width; ++x) {
                d[x * 3] = s[x * 4];
                d[x * 3 + 1] = s[x * 4 + 1];
                d[x * 3 + 2] = s[x * 4 + 2];
            }
        }
        if (FAILED(frame->WritePixels(static_cast<UINT>(px.height), stride, static_cast<UINT>(rgb.size()), rgb.data())))
            return false;
    } else if (FAILED(frame->WritePixels(static_cast<UINT>(px.height), static_cast<UINT>(px.stride),
                                         static_cast<UINT>(static_cast<size_t>(px.stride) * px.height),
                                         const_cast<uint8_t*>(px.bgra.data())))) {
        return false;
    }
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

} // namespace

std::vector<uint8_t> encodePng(const Pixels& px, bool opaque) {
    std::vector<uint8_t> out;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !encodeTo(stream.Get(), px, opaque)) return out;
    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME))) return out;
    out.resize(static_cast<size_t>(st.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG read = 0;
    if (FAILED(stream->Read(out.data(), static_cast<ULONG>(out.size()), &read))) out.clear();
    out.resize(read);
    return out;
}

bool savePng(const Pixels& px, const std::wstring& path, bool opaque) {
    auto* wic = Device::get().wic();
    ComPtr<IWICStream> stream;
    return wic && SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           encodeTo(stream.Get(), px, opaque);
}

} // namespace st::gfx
