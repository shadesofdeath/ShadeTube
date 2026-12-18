// Headphones, Bluetooth and calls on Windows (see AudioFocus.h): the COM watcher.
#include "app/AudioFocus.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <windows.h>

// PKEY_AudioEndpoint_FormFactor / PKEY_Device_EnumeratorName are only declared unless INITGUID is set where they are
// first included (selectany: other files defining them too is fine).
#include <initguid.h>

#include <audiopolicy.h>
#include <mmdeviceapi.h>   // before the device keys: it brings DEFINE_PROPERTYKEY (propkeydef.h)
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>

namespace st::app::audiofocus {

using Microsoft::WRL::ComPtr;

// ---- Watcher --------------------------------------------------------------------------------------------------------

namespace {

// What the COM callbacks hand to the watcher thread (they must return quickly and must not call back into the
// enumerator; the thread resolves the device kind and reports).
struct Raw {
    enum class Kind { DefaultChanged, StateChanged, CallStarted, CallEnded } kind;
    std::wstring id;
    bool active = false;
};

class Queue {
public:
    Queue() : wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
    ~Queue() {
        if (wake_) CloseHandle(wake_);
    }
    void push(Raw r) {
        {
            std::lock_guard lock(mutex_);
            items_.push_back(std::move(r));
        }
        SetEvent(wake_);
    }
    std::deque<Raw> take() {
        std::lock_guard lock(mutex_);
        return std::exchange(items_, {});
    }
    void wake() { SetEvent(wake_); }
    HANDLE handle() const { return wake_; }

private:
    HANDLE wake_;
    std::mutex mutex_;
    std::deque<Raw> items_;
};

class DeviceClient final : public IMMNotificationClient {
public:
    explicit DeviceClient(Queue& q) : q_(q) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG r = --refs_;
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR id) override {
        if (flow == eRender && role == eConsole) q_.push({Raw::Kind::DefaultChanged, id ? id : L"", false});
        return S_OK;
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR id, DWORD state) override {
        if (id) q_.push({Raw::Kind::StateChanged, id, state == DEVICE_STATE_ACTIVE});
        return S_OK;
    }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR id) override {
        if (id) q_.push({Raw::Kind::StateChanged, id, false});
        return S_OK;
    }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }   // a new device is reported active by its state
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    ~DeviceClient() = default;
    Queue& q_;
    std::atomic<ULONG> refs_{1};
};

class DuckClient final : public IAudioVolumeDuckNotification {
public:
    explicit DuckClient(Queue& q) : q_(q) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioVolumeDuckNotification)) {
            *ppv = static_cast<IAudioVolumeDuckNotification*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG r = --refs_;
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP OnVolumeDuckNotification(LPCWSTR, UINT32) override {
        q_.push({Raw::Kind::CallStarted, {}, false});
        return S_OK;
    }
    STDMETHODIMP OnVolumeUnduckNotification(LPCWSTR) override {
        q_.push({Raw::Kind::CallEnded, {}, false});
        return S_OK;
    }

private:
    ~DuckClient() = default;
    Queue& q_;
    std::atomic<ULONG> refs_{1};
};

} // namespace

struct Watcher::Impl {
    std::function<void(const Event&)> sink;
    Queue queue;
    std::thread thread;
    std::atomic<bool> quit{false};
    std::atomic<bool> running{false};

    std::mutex mutex;              // guards the two settings below (any thread -> the watcher thread)
    std::wstring preferred;
    bool optOut = false;
    bool settingsChanged = false;

    // Watcher thread only.
    ComPtr<IMMDeviceEnumerator> enumerator;
    DeviceClient* deviceClient = nullptr;
    DuckClient* duckClient = nullptr;
    ComPtr<IAudioSessionManager2> sessions;   // of the device the duck notification is registered on
    ComPtr<IAudioSessionControl2> session;
    std::wstring duckDevice;
    std::wstring defaultId;
    std::unordered_map<std::wstring, bool> kinds;

    bool personal(const std::wstring& id) {
        if (id.empty()) return false;
        if (const auto it = kinds.find(id); it != kinds.end()) return it->second;
        bool result = false;
        ComPtr<IMMDevice> dev;
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(enumerator->GetDevice(id.c_str(), &dev)) && SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(props->GetValue(PKEY_AudioEndpoint_FormFactor, &v)) && v.vt == VT_UI4)
                result = v.ulVal == Headphones || v.ulVal == Headset || v.ulVal == Handset;
            PropVariantClear(&v);
            if (!result && SUCCEEDED(props->GetValue(PKEY_Device_EnumeratorName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) {
                std::wstring e = v.pwszVal;
                std::transform(e.begin(), e.end(), e.begin(), ::towupper);
                result = e.rfind(L"BTH", 0) == 0;   // BTHENUM, BTHHFENUM, BTHLEDEVICE...
            }
            PropVariantClear(&v);
        }
        kinds[id] = result;
        return result;
    }

    bool isActive(const std::wstring& id) {
        if (id.empty()) return false;
        ComPtr<IMMDevice> dev;
        DWORD state = 0;
        return SUCCEEDED(enumerator->GetDevice(id.c_str(), &dev)) && SUCCEEDED(dev->GetState(&state)) && state == DEVICE_STATE_ACTIVE;
    }

    std::wstring currentDefault() {
        ComPtr<IMMDevice> dev;
        LPWSTR id = nullptr;
        std::wstring out;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && SUCCEEDED(dev->GetId(&id)) && id) {
            out = id;
            CoTaskMemFree(id);
        }
        return out;
    }

    void unregisterDuck() {
        if (sessions && duckClient) sessions->UnregisterDuckNotification(duckClient);
        if (session) session->SetDuckingPreference(FALSE);
        session.Reset();
        sessions.Reset();
        duckDevice.clear();
    }

    // The call notification lives on the session manager of the device that plays: (re)registered when that changes.
    void registerDuck(const std::wstring& deviceId, bool wantOptOut) {
        if (deviceId == duckDevice && sessions) {
            if (session) session->SetDuckingPreference(wantOptOut ? TRUE : FALSE);
            return;
        }
        unregisterDuck();
        if (deviceId.empty()) return;
        ComPtr<IMMDevice> dev;
        if (FAILED(enumerator->GetDevice(deviceId.c_str(), &dev))) return;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(sessions.GetAddressOf()))))
            return;
        // This process' default session (the one the engine's stream joins): its id keeps our own stream out of the
        // notifications, and its ducking preference is what Windows' attenuation reads.
        ComPtr<IAudioSessionControl> control;
        LPWSTR sessionId = nullptr;
        if (SUCCEEDED(sessions->GetAudioSessionControl(nullptr, 0, &control)) && SUCCEEDED(control.As(&session))) {
            session->SetDuckingPreference(wantOptOut ? TRUE : FALSE);
            session->GetSessionInstanceIdentifier(&sessionId);
        }
        const HRESULT hr = sessions->RegisterDuckNotification(sessionId, duckClient);
        if (sessionId) CoTaskMemFree(sessionId);
        if (FAILED(hr)) {
            ST_LOG_WARN("audiofocus", "call notifications unavailable (0x{:08x})", static_cast<unsigned>(hr));
            sessions.Reset();
            session.Reset();
            return;
        }
        duckDevice = deviceId;
    }

    void run() {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            ST_LOG_WARN("audiofocus", "no device enumerator: headphones / call handling off");
            if (SUCCEEDED(co)) CoUninitialize();
            return;
        }
        deviceClient = new DeviceClient(queue);
        duckClient = new DuckClient(queue);
        enumerator->RegisterEndpointNotificationCallback(deviceClient);
        running = true;

        auto settings = [this] {
            std::lock_guard lock(mutex);
            settingsChanged = false;
            return std::pair{preferred, optOut};
        };
        auto [pref, opt] = settings();
        defaultId = currentDefault();
        auto inUse = [&] { return !pref.empty() && isActive(pref) ? pref : defaultId; };
        sink({Event::Kind::Init, {defaultId, personal(defaultId)}, isActive(pref)});
        registerDuck(inUse(), opt);

        while (!quit) {
            WaitForSingleObject(queue.handle(), INFINITE);
            if (quit) break;
            bool resync = false;
            {
                std::lock_guard lock(mutex);
                if (settingsChanged) {
                    settingsChanged = false;
                    const bool prefChanged = pref != preferred;
                    pref = preferred;
                    opt = optOut;
                    resync = true;
                    if (prefChanged) sink({Event::Kind::Init, {defaultId, personal(defaultId)}, isActive(pref)});
                }
            }
            for (Raw& r : queue.take()) {
                switch (r.kind) {
                case Raw::Kind::DefaultChanged:
                    if (r.id == defaultId) break;
                    defaultId = r.id;
                    sink({Event::Kind::DefaultChanged, {r.id, personal(r.id)}, true});
                    resync = true;
                    break;
                case Raw::Kind::StateChanged:
                    sink({Event::Kind::StateChanged, {r.id, personal(r.id)}, r.active});
                    if (r.id == pref || r.id == duckDevice) resync = true;
                    break;
                case Raw::Kind::CallStarted: sink({Event::Kind::CallStarted, {}, false}); break;
                case Raw::Kind::CallEnded: sink({Event::Kind::CallEnded, {}, false}); break;
                }
            }
            if (resync) registerDuck(inUse(), opt);
        }

        running = false;
        unregisterDuck();
        enumerator->UnregisterEndpointNotificationCallback(deviceClient);
        deviceClient->Release();
        duckClient->Release();
        enumerator.Reset();
        if (SUCCEEDED(co)) CoUninitialize();
    }
};

Watcher::Watcher(std::function<void(const Event&)> sink, std::wstring preferred, bool optOut) : impl_(std::make_unique<Impl>()) {
    impl_->sink = std::move(sink);
    impl_->preferred = std::move(preferred);
    impl_->optOut = optOut;
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
}

Watcher::~Watcher() {
    impl_->quit = true;
    impl_->queue.wake();
    if (impl_->thread.joinable()) impl_->thread.join();
}

void Watcher::setPreferred(std::wstring id) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->preferred == id) return;
        impl_->preferred = std::move(id);
        impl_->settingsChanged = true;
    }
    impl_->queue.wake();
}

void Watcher::setOptOut(bool optOut) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->optOut == optOut) return;
        impl_->optOut = optOut;
        impl_->settingsChanged = true;
    }
    impl_->queue.wake();
}

bool Watcher::running() const { return impl_->running; }

} // namespace st::app::audiofocus
