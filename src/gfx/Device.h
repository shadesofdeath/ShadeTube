#pragma once
// Process-wide graphics objects: factories (D2D, DirectWrite, WIC) and ONE D3D11/D2D device shared by
// every window (main window + mini player), so device-dependent resources (bitmaps, icon masks) can be
// shared. WindowTarget owns the per-HWND flip-model swap chain and device context (an opaque HWND swap chain, or a
// premultiplied composition swap chain on a DirectComposition visual for a window with a system backdrop).
//
// Device loss (a driver update or reset, a TDR, an external GPU unplugged): EndDraw / Present reporting
// D2DERR_RECREATE_TARGET / DXGI_ERROR_DEVICE_REMOVED / _RESET recreates the device and `generation()` increments; caches
// compare generations and drop stale resources. A loss seen anywhere else (ResizeBuffers, creating a swap chain or a
// bitmap) is noted with lost() and the next WindowTarget::begin() recreates the device before drawing; begin() also
// asks GetDeviceRemovedReason() before it creates a swap chain (a device removed while no window was drawn) and, if the
// creation still fails on a removed device, recreates it and tries once more. Whatever is left (no device can be made
// at all) is thrown to ui::Window::render(), which retries with a back-off: a frame never ends the app.
//
// Idle release: while no window is on screen the app calls release(), which drops the device and everything created
// on it, so the driver hands back its memory (command buffers, shader and pipeline caches, swap chains, textures:
// tens of MB). Every holder of a device-dependent object therefore registers a release hook (DeviceHook) that resets
// it: one object left behind would keep the whole device alive. The next frame's ensure() creates a new device.
//
// Linux (Device_linux.cpp): drawing is cairo on image surfaces in process memory, so there is no device to create, lose
// or release; Device keeps the same interface (release hooks still run on release(), generation() stays 1) so the
// callers are written once.
#include "gfx/Bitmap.h"
#include "gfx/ComPtr.h"

#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <d2d1_3.h>
#include <d3d11_1.h>
#include <dcomp.h>
#include <dwrite_3.h>
#include <dxgi1_3.h>
#include <wincodec.h>

namespace st::gfx {

class Device {
public:
    static Device& get();

    void init();           // factories + device (call once on the UI thread)
    void recreate();       // after device loss
    // A failed call on the device: true when `hr` (or the device's removed reason) says the device is gone; the loss is
    // noted and recoverIfLost() / the next WindowTarget::begin() recreates it outside of any frame.
    bool lost(HRESULT hr);
    // Recreates the device when a loss was noted or GetDeviceRemovedReason() reports one. True: recreated.
    bool recoverIfLost();
    // S_OK, or why the device is gone (GetDeviceRemovedReason; the dev hook's simulated removal too).
    HRESULT removedReason() const;
    static bool isLossCode(HRESULT hr);
    // Dev (SHADETUBE_GPU_LOSS=<point>[:<n>][,...], docs/DEVELOPMENT.md 5.4): the n-th time (default the first) a point is
    // reached, the device acts as removed from then on until it is recreated: that call and every later one on the
    // device fail with DXGI_ERROR_DEVICE_REMOVED, removedReason() says so. Points: resize (ResizeBuffers), create (a
    // swap chain is created: the first frame, a window shown from the tray or from behind the mini player), present.
    enum class LossPoint { Resize, Create, Present };
    bool simulatedLossAt(LossPoint point);
    bool simulatedRemoved() const { return simRemoved_; }
    void release();        // idle: drop the device and every device-dependent object (release hooks)
    void ensure();         // (re)create the device after release(); no-op while it exists
    bool ready() const { return d3d_ != nullptr; }
    void trim();           // release driver/D2D caches (window minimized): ClearResources + trimPool()
    // Hands back what the driver keeps of GPU objects already released. Its pools grow to the peak use and stay there
    // (on an integrated GPU they are the process's own memory: a 1 MB bitmap costs ~1.3 MB of private commit, and
    // releasing it gives nothing back) until the immediate context is flushed (released resources are destroyed only
    // then) and IDXGIDevice3::Trim runs. Live resources and D2D's caches are untouched, so frames after it cost the same.
    void trimPool();

    // Runs on the UI thread right before the device goes (release() or device loss). Returns a token for
    // removeReleaseHook(); objects that live shorter than the process use DeviceHook instead.
    int addReleaseHook(std::function<void()> hook);
    void removeReleaseHook(int token);

    // This process's use of the adapter's memory segments (IDXGIAdapter3::QueryVideoMemoryInfo): local = dedicated
    // video memory on a discrete GPU (on an integrated one, the shared system memory it treats as local).
    struct GpuMemory {
        uint64_t local = 0, nonLocal = 0;
    };
    GpuMemory gpuMemory() const;
    void shutdown();

    ID2D1Factory6* d2dFactory() const { return d2dFactory_.Get(); }
    IDWriteFactory7* dwrite() const { return dwrite_.Get(); }
    IWICImagingFactory2* wic() const { return wic_.Get(); }   // free-threaded: usable on workers
    ID3D11Device* d3d() const { return d3d_.Get(); }
    IDXGIDevice1* dxgi() const { return dxgi_.Get(); }
    ID2D1Device5* d2dDevice() const { return d2dDevice_.Get(); }

    // A resource-creation context (not bound to a window) for building bitmaps outside of a frame.
    ID2D1DeviceContext5* resourceContext() const { return resourceDc_.Get(); }

    uint64_t generation() const { return generation_; }

private:
    void createDevice();
    void dropDevice();   // runs the release hooks, then releases the D3D / D2D devices

    ComPtr<ID2D1Factory6> d2dFactory_;
    ComPtr<IDWriteFactory7> dwrite_;
    ComPtr<IWICImagingFactory2> wic_;
    ComPtr<ID3D11Device> d3d_;
    ComPtr<IDXGIDevice1> dxgi_;
    ComPtr<ID2D1Device5> d2dDevice_;
    ComPtr<ID2D1DeviceContext5> resourceDc_;
    uint64_t generation_ = 0;
    bool lostNoted_ = false;    // lost(): recreate before the next frame
    bool simRemoved_ = false;   // dev hook: acts as removed until recreated
    std::vector<std::pair<int, std::function<void()>>> releaseHooks_;
    int nextHook_ = 0;
};

// A release hook for the lifetime of its owner (a view holding a baked bitmap, a window's swap chain).
class DeviceHook {
public:
    explicit DeviceHook(std::function<void()> onRelease) : token_(Device::get().addReleaseHook(std::move(onRelease))) {}
    ~DeviceHook() { Device::get().removeReleaseHook(token_); }
    DeviceHook(const DeviceHook&) = delete;
    DeviceHook& operator=(const DeviceHook&) = delete;

private:
    int token_;
};

class WindowTarget {
public:
    explicit WindowTarget(HWND hwnd);
    ~WindowTarget();

    // Physical pixel size + DPI. Resizes the swap chain buffers when changed; the swap chain itself is created by the
    // first begin(), so a window that is never shown (autostart into the tray) never costs one.
    void resize(UINT widthPx, UINT heightPx, float dpi);

    // Returns nullptr when the window has no area (minimized). Must be paired with end(). Recreates the device
    // after an idle release.
    ID2D1DeviceContext5* begin();
    // Presents (vsync; `syncInterval` > 1: the frame stays that many refreshes, ui::frame::requestNextEvery). Returns
    // false if the device was lost (caller should redraw next frame).
    bool end(UINT syncInterval = 1);
    // A frame that threw between begin() and end(): ends the draw and drops the swap chain (the next begin() builds it).
    void abandon();

    // Blocks until the swap chain can accept a new frame (low-latency pacing). Handle for MsgWait.
    HANDLE frameLatencyWaitable() const { return waitable_; }

    // Composition mode, for a window with a DWM system backdrop (Mica): the swap chain has premultiplied alpha and is
    // shown through DirectComposition (one visual on the HWND), so pixels with alpha < 1 let the backdrop show
    // through; opaque frames look exactly as with the HWND swap chain. Chosen before the first frame and kept for the
    // window's lifetime (device loss and idle release recreate it the same way): a live window switched from its
    // HWND swap chain to a composition one keeps showing the released swap chain's last frame underneath. If
    // DirectComposition fails, the target falls back to the HWND swap chain and composition() turns false.
    void useComposition();
    bool composition() const { return composition_; }

    bool hasSwapChain() const { return swapChain_ != nullptr; }
    // Drops the swap chain and the window's context (a hidden window: two window-sized buffers of GPU memory); the next
    // begin() creates them again.
    void release() { releaseDeviceResources(); }
    float dpi() const { return dpi_; }
    float scale() const { return dpi_ / 96.f; }
    UINT widthPx() const { return width_; }
    UINT heightPx() const { return height_; }

private:
    void createSwapChain();
    void createComposition(IDXGIFactory2* factory, DXGI_SWAP_CHAIN_DESC1& desc, ComPtr<IDXGISwapChain1>& sc);   // throws
    void createTargetBitmap();
    void releaseDeviceResources();

    HWND hwnd_;
    ComPtr<IDXGISwapChain2> swapChain_;
    // Composition mode: the DirectComposition device, the HWND target and the visual showing the swap chain. The DComp
    // device references the DXGI device, so they go with the swap chain on every release (device loss, idle release).
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> dcompVisual_;
    ComPtr<ID2D1DeviceContext5> dc_;
    ComPtr<ID2D1Bitmap1> target_;
    HANDLE waitable_ = nullptr;
    UINT width_ = 0, height_ = 0;
    float dpi_ = 96.f;
    uint64_t generation_ = 0;
    bool composition_ = false;
    bool drawing_ = false;    // between begin() and end()
    DeviceHook hook_{[this] { releaseDeviceResources(); }};
};

} // namespace st::gfx
#else   // ---- Linux ------------------------------------------------------------------------------------------------

namespace st::gfx {

class Device {
public:
    static Device& get();

    void init();                  // fontconfig / Pango set-up is Fonts::init(); nothing else to create
    void recreate() {}
    bool recoverIfLost() { return false; }
    void release();               // runs the release hooks (holders drop their baked bitmaps), as on Windows
    void ensure() {}
    bool ready() const { return true; }
    void trim();                  // returns freed heap pages to the system (malloc_trim)
    void trimPool() {}
    enum class LossPoint { Resize, Create, Present };
    bool simulatedLossAt(LossPoint) { return false; }
    bool simulatedRemoved() const { return false; }
    int addReleaseHook(std::function<void()> hook);
    void removeReleaseHook(int token);
    struct GpuMemory {
        uint64_t local = 0, nonLocal = 0;
    };
    GpuMemory gpuMemory() const { return {}; }
    void shutdown();
    uint64_t generation() const { return 1; }

private:
    std::vector<std::pair<int, std::function<void()>>> releaseHooks_;
    int nextHook_ = 0;
};

class DeviceHook {
public:
    explicit DeviceHook(std::function<void()> onRelease) : token_(Device::get().addReleaseHook(std::move(onRelease))) {}
    ~DeviceHook() { Device::get().removeReleaseHook(token_); }
    DeviceHook(const DeviceHook&) = delete;
    DeviceHook& operator=(const DeviceHook&) = delete;

private:
    int token_;
};

} // namespace st::gfx
#endif
