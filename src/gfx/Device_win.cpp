#include "gfx/Device.h"

#include "core/Log.h"

#include <algorithm>
#include <dxgi1_4.h>

#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "dxguid.lib")

namespace st::gfx {

static void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        ST_LOG_ERROR("gfx", "{} failed: 0x{:08X}", what, static_cast<unsigned>(hr));
        throw std::runtime_error(std::string(what) + " failed");
    }
}

Device& Device::get() {
    static Device instance;
    return instance;
}

void Device::init() {
    D2D1_FACTORY_OPTIONS opts{};
#ifndef NDEBUG
    opts.debugLevel = D2D1_DEBUG_LEVEL_WARNING;
#endif
    // Multi-threaded factory: worker threads create geometry/WIC bitmaps safely.
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory6), &opts,
                                   reinterpret_cast<void**>(d2dFactory_.GetAddressOf()));
    if (FAILED(hr)) {  // debug layer not installed
        opts.debugLevel = D2D1_DEBUG_LEVEL_NONE;
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory6), &opts,
                               reinterpret_cast<void**>(d2dFactory_.GetAddressOf()));
    }
    check(hr, "D2D1CreateFactory");
    check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory7),
                              reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())),
          "DWriteCreateFactory");
    check(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_)),
          "WIC factory");
    createDevice();
}

void Device::createDevice() {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    // PREVENT_INTERNAL_THREADING_OPTIMIZATIONS: no driver worker threads. They exist to take CPU work off games' render
    // threads; a UI submitting a few hundred draws per frame gains nothing, and their command buffers and stacks cost
    // ~20 MB of commit (measured on Intel UHD: device creation +33 MB -> +14 MB).
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                                   D3D11_SDK_VERSION, d3d_.ReleaseAndGetAddressOf(), nullptr, nullptr);
    if (FAILED(hr)) {
        ST_LOG_WARN("gfx", "hardware device unavailable (0x{:08X}), falling back to WARP", static_cast<unsigned>(hr));
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, d3d_.ReleaseAndGetAddressOf(), nullptr, nullptr);
    }
    check(hr, "D3D11CreateDevice");
    check(d3d_.As(&dxgi_), "IDXGIDevice1");
    dxgi_->SetMaximumFrameLatency(1);
    check(d2dFactory_->CreateDevice(dxgi_.Get(), d2dDevice_.ReleaseAndGetAddressOf()), "ID2D1Device");
    // D2D caches intermediate effect textures up to this budget. On integrated GPUs those textures live in
    // system memory and count against the process, so keep the cache small (effects we use are cheap to redo).
    d2dDevice_->SetMaximumTextureMemory(24ull * 1024 * 1024);
    ComPtr<ID2D1DeviceContext> dc;
    check(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc), "resource context");
    check(dc.As(&resourceDc_), "ID2D1DeviceContext5");
    lostNoted_ = false;
    simRemoved_ = false;
    ++generation_;
    ST_LOG_INFO("gfx", "graphics device created (generation {})", generation_);
}

Device::GpuMemory Device::gpuMemory() const {
    GpuMemory m;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter3> adapter3;
    if (!dxgi_ || FAILED(dxgi_->GetAdapter(&adapter)) || FAILED(adapter.As(&adapter3))) return m;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) m.local = info.CurrentUsage;
    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info))) m.nonLocal = info.CurrentUsage;
    return m;
}

void Device::trim() {
    if (d2dDevice_) d2dDevice_->ClearResources(0);
    trimPool();
}

void Device::trimPool() {
    if (!d3d_) return;
    // Without the flush, Trim finds the released resources still pending destruction and keeps their memory (measured on
    // Intel UHD: 37 MB of released bitmaps came back only with Flush + Trim, not with Trim alone).
    ComPtr<ID3D11DeviceContext> immediate;
    d3d_->GetImmediateContext(&immediate);
    if (immediate) immediate->Flush();
    ComPtr<IDXGIDevice3> dxgi3;
    if (dxgi_ && SUCCEEDED(dxgi_.As(&dxgi3))) dxgi3->Trim();
}

int Device::addReleaseHook(std::function<void()> hook) {
    releaseHooks_.emplace_back(++nextHook_, std::move(hook));
    return nextHook_;
}

void Device::removeReleaseHook(int token) {
    std::erase_if(releaseHooks_, [token](const auto& h) { return h.first == token; });
}

void Device::dropDevice() {
    for (size_t i = 0; i < releaseHooks_.size(); ++i) releaseHooks_[i].second();
    resourceDc_.Reset();
    d2dDevice_.Reset();
    dxgi_.Reset();
    // The D3D device goes with its last reference; anything still holding one keeps all of its memory.
    if (const unsigned long left = d3d_.Reset())
        ST_LOG_WARN("gfx", "released device still has {} references", left);
}

void Device::recreate() {
    dropDevice();
    createDevice();
}

bool Device::isLossCode(HRESULT hr) {
    return hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

HRESULT Device::removedReason() const {
    if (!d3d_) return S_OK;
    if (simRemoved_) return DXGI_ERROR_DEVICE_REMOVED;
    return d3d_->GetDeviceRemovedReason();
}

bool Device::lost(HRESULT hr) {
    if (!d3d_) return false;
    const HRESULT reason = removedReason();
    if (!isLossCode(hr) && reason == S_OK) return false;
    if (!lostNoted_)
        ST_LOG_WARN("gfx", "device lost (0x{:08X}, removed reason 0x{:08X})", static_cast<unsigned>(hr), static_cast<unsigned>(reason));
    lostNoted_ = true;
    return true;
}

bool Device::recoverIfLost() {
    if (!d3d_) return false;
    const HRESULT reason = removedReason();
    if (!lostNoted_ && reason == S_OK) return false;
    ST_LOG_WARN("gfx", "recreating the lost device (removed reason 0x{:08X})", static_cast<unsigned>(reason));
    recreate();
    return true;
}

// Dev: SHADETUBE_GPU_LOSS=<point>[:<n>][,<point>[:<n>]...] (resize, create, present).
bool Device::simulatedLossAt(LossPoint point) {
    struct Arm {
        LossPoint point = LossPoint::Resize;
        int at = 1, seen = 0;
    };
    static std::vector<Arm> arms = [] {
        std::vector<Arm> out;
        wchar_t buf[256]{};
        if (GetEnvironmentVariableW(L"SHADETUBE_GPU_LOSS", buf, 256) == 0) return out;
        const std::wstring spec = buf;
        size_t start = 0;
        while (start < spec.size()) {
            const size_t comma = std::min(spec.find(L',', start), spec.size());
            std::wstring item = spec.substr(start, comma - start);
            start = comma + 1;
            Arm a;
            if (const size_t colon = item.find(L':'); colon != std::wstring::npos) {
                a.at = std::max(1, _wtoi(item.c_str() + colon + 1));
                item.resize(colon);
            }
            if (item == L"resize") a.point = LossPoint::Resize;
            else if (item == L"create") a.point = LossPoint::Create;
            else if (item == L"present") a.point = LossPoint::Present;
            else continue;
            out.push_back(a);
        }
        return out;
    }();
    for (auto& a : arms) {
        if (a.point != point || ++a.seen != a.at) continue;
        static const char* const names[] = {"resize", "create", "present"};
        ST_LOG_WARN("gfx", "dev: simulated device removal at {} #{}", names[static_cast<int>(point)], a.at);
        simRemoved_ = true;
    }
    return simRemoved_;
}

void Device::release() {
    if (!d3d_) return;
    dropDevice();
    ST_LOG_INFO("gfx", "graphics device released (idle)");
}

void Device::ensure() {
    if (!d3d_) createDevice();
}

void Device::shutdown() {
    resourceDc_.Reset();
    d2dDevice_.Reset();
    dxgi_.Reset();
    d3d_.Reset();
    wic_.Reset();
    dwrite_.Reset();
    d2dFactory_.Reset();
}

// ---------------------------------------------------------------------------------------------------

WindowTarget::WindowTarget(HWND hwnd) : hwnd_(hwnd) {}

WindowTarget::~WindowTarget() { releaseDeviceResources(); }

void WindowTarget::releaseDeviceResources() {
    if (dc_) dc_->SetTarget(nullptr);
    target_.Reset();
    dc_.Reset();
    // The visual leaves the window before its device and swap chain go.
    if (dcompTarget_) dcompTarget_->SetRoot(nullptr);
    if (dcomp_) dcomp_->Commit();
    dcompVisual_.Reset();
    dcompTarget_.Reset();
    dcomp_.Reset();
    swapChain_.Reset();
    if (waitable_) CloseHandle(waitable_);
    waitable_ = nullptr;
}

void WindowTarget::useComposition() {
    if (!swapChain_) composition_ = true;   // a window that has presented keeps its swap chain kind
}

void WindowTarget::createComposition(IDXGIFactory2* factory, DXGI_SWAP_CHAIN_DESC1& desc, ComPtr<IDXGISwapChain1>& sc) {
    // Flip sequential, stretch scaling (the visual shows the buffer 1:1 anyway) and premultiplied alpha, which DWM
    // blends over the window's system backdrop.
    auto& dev = Device::get();
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    check(factory->CreateSwapChainForComposition(dev.d3d(), &desc, nullptr, &sc), "CreateSwapChainForComposition");
    check(DCompositionCreateDevice(dev.dxgi(), IID_PPV_ARGS(&dcomp_)), "DCompositionCreateDevice");
    check(dcomp_->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_), "CreateTargetForHwnd");
    check(dcomp_->CreateVisual(&dcompVisual_), "CreateVisual");
    check(dcompVisual_->SetContent(sc.Get()), "IDCompositionVisual::SetContent");
    check(dcompTarget_->SetRoot(dcompVisual_.Get()), "IDCompositionTarget::SetRoot");
    check(dcomp_->Commit(), "IDCompositionDevice::Commit");
}

void WindowTarget::createSwapChain() {
    auto& dev = Device::get();
    ComPtr<IDXGIAdapter> adapter;
    dev.dxgi()->GetAdapter(&adapter);
    ComPtr<IDXGIFactory2> factory;
    adapter->GetParent(IID_PPV_ARGS(&factory));

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = std::max(1u, width_);
    desc.Height = std::max(1u, height_);
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    ComPtr<IDXGISwapChain1> sc;
    if (dev.simulatedLossAt(Device::LossPoint::Create)) check(DXGI_ERROR_DEVICE_REMOVED, "CreateSwapChain (simulated loss)");
    if (composition_) {
        try {
            createComposition(factory.Get(), desc, sc);
        } catch (const std::exception&) {
            dcompVisual_.Reset();
            dcompTarget_.Reset();
            dcomp_.Reset();
            sc.Reset();
            if (dev.lost(E_FAIL)) throw;   // a removed device, not DirectComposition: keep composition for the new one
            ST_LOG_WARN("gfx", "composition swap chain unavailable, using the window swap chain");
            composition_ = false;
        }
    }
    if (!composition_) {
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.Scaling = DXGI_SCALING_NONE;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        HRESULT hr = factory->CreateSwapChainForHwnd(dev.d3d(), hwnd_, &desc, nullptr, nullptr, &sc);
        check(hr, "CreateSwapChainForHwnd");
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
    }
    check(sc.As(&swapChain_), "IDXGISwapChain2");
    swapChain_->SetMaximumFrameLatency(1);
    waitable_ = swapChain_->GetFrameLatencyWaitableObject();

    ComPtr<ID2D1DeviceContext> dc;
    check(dev.d2dDevice()->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc), "window context");
    check(dc.As(&dc_), "ID2D1DeviceContext5");
    dc_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    generation_ = dev.generation();
}

void WindowTarget::createTargetBitmap() {
    ComPtr<IDXGISurface> surface;
    check(swapChain_->GetBuffer(0, IID_PPV_ARGS(&surface)), "GetBuffer");
    const auto alpha = composition_ ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha), dpi_, dpi_);
    check(dc_->CreateBitmapFromDxgiSurface(surface.Get(), &props, target_.ReleaseAndGetAddressOf()), "target bitmap");
    dc_->SetTarget(target_.Get());
    dc_->SetDpi(dpi_, dpi_);
}

void WindowTarget::resize(UINT w, UINT h, float dpi) {
    if (w == width_ && h == height_ && dpi == dpi_) return;
    width_ = w;
    height_ = h;
    dpi_ = dpi;
    if (w == 0 || h == 0 || !swapChain_) return;   // no swap chain yet: begin() creates it at this size
    auto& dev = Device::get();
    if (generation_ != dev.generation()) {
        releaseDeviceResources();
        return;
    }
    dc_->SetTarget(nullptr);
    target_.Reset();
    // Called from the window procedure (WM_SIZE, WM_DPICHANGED): nothing may throw from here. A failure drops the swap
    // chain; a lost device is noted and the next begin() recreates it before it builds a new one.
    HRESULT hr = dev.simulatedLossAt(Device::LossPoint::Resize)
                     ? DXGI_ERROR_DEVICE_REMOVED
                     : swapChain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (SUCCEEDED(hr)) {
        try {
            createTargetBitmap();
            return;
        } catch (const std::exception&) {
            hr = E_FAIL;
        }
    }
    ST_LOG_WARN("gfx", "ResizeBuffers failed (0x{:08X})", static_cast<unsigned>(hr));
    releaseDeviceResources();
    dev.lost(hr);
}

ID2D1DeviceContext5* WindowTarget::begin() {
    if (width_ == 0 || height_ == 0) return nullptr;
    auto& dev = Device::get();
    dev.ensure();
    if (!swapChain_ || generation_ != dev.generation()) {
        releaseDeviceResources();
        // A device that went while nothing was drawn (a driver update with the window in the tray, a failed
        // ResizeBuffers) is only noticed here: recreate it first, and once more if the swap chain still can't be made on
        // a removed device. Anything else is thrown to Window::render(), which tries again later.
        dev.recoverIfLost();
        try {
            createSwapChain();
            createTargetBitmap();
        } catch (const std::exception&) {
            releaseDeviceResources();
            if (!dev.recoverIfLost()) throw;
            createSwapChain();
            createTargetBitmap();
        }
    }
    dc_->BeginDraw();
    dc_->SetTransform(D2D1::Matrix3x2F::Identity());
    drawing_ = true;
    return dc_.Get();
}

bool WindowTarget::end(UINT syncInterval) {
    drawing_ = false;
    auto& dev = Device::get();
    HRESULT hr = dc_->EndDraw();
    if (SUCCEEDED(hr)) {
        DXGI_PRESENT_PARAMETERS params{};
        hr = dev.simulatedLossAt(Device::LossPoint::Present)
                 ? DXGI_ERROR_DEVICE_REMOVED
                 : swapChain_->Present1(std::clamp(syncInterval, 1u, 4u), 0, &params);
    }
    if (FAILED(hr) && dev.lost(hr)) {
        releaseDeviceResources();
        dev.recoverIfLost();
        return false;
    }
    return true;
}

void WindowTarget::abandon() {
    if (drawing_ && dc_) dc_->EndDraw();   // whatever it reports: the context goes next
    drawing_ = false;
    releaseDeviceResources();
}

} // namespace st::gfx
