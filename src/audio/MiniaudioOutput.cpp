#include "audio/MiniaudioOutput.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <miniaudio.h>

#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>

namespace st::audio {

namespace {

constexpr uint32_t kRingMs = 40;     // the ring the engine fills (WASAPI shared mode's buffer: 40 ms)
constexpr uint32_t kPeriodMs = 10;   // the device's period; it keeps a few of them
constexpr uint64_t kPreferredCheckMs = 3000;

// ---- the simulated outage (simulateOutage / SHADETUBE_AUDIO_OUTAGE), as in WasapiOutput ---------------------------

std::atomic<bool> g_outage{false};

struct OutageWindow {
    uint64_t start = 0, from = 0, to = 0;   // to == 0: none
};

const OutageWindow& outageWindow() {
    static const OutageWindow w = [] {
        OutageWindow r;
        unsigned long long from = 0, to = 0;
        if (const char* v = std::getenv("SHADETUBE_AUDIO_OUTAGE"); v && std::sscanf(v, "%llu-%llu", &from, &to) == 2 && to > from) {
            r = {plat::tickMs(), from, to};
            ST_LOG_INFO("audio", "simulated device outage {}-{} ms after startup", from, to);
        }
        return r;
    }();
    return w;
}

bool outageNow() {
    if (g_outage.load(std::memory_order_relaxed)) return true;
    const OutageWindow& w = outageWindow();
    if (w.to == 0) return false;
    const uint64_t t = plat::tickMs() - w.start;
    return t >= w.from && t < w.to;
}

// ---- the process-wide miniaudio context ----------------------------------------------------------------------------

struct Context {
    ma_context ctx{};
    bool ok = false;
    std::mutex mutex;   // enumeration / device info (ma_context calls are not thread-safe)
};

Context& context() {
    static Context* c = [] {
        auto* r = new Context;   // never destroyed: devices may outlive static destruction order
        std::vector<ma_backend> backends;
        const char* env = std::getenv("SHADETUBE_AUDIO_BACKEND");
        const std::string want = env ? env : "";
        if (want == "null") backends = {ma_backend_null};
        else if (want == "pulse" || want == "pulseaudio") backends = {ma_backend_pulseaudio};
        else if (want == "alsa") backends = {ma_backend_alsa};
#ifdef __APPLE__
        else backends = {ma_backend_coreaudio};
#elif defined(__ANDROID__)
        else backends = {ma_backend_aaudio};
#else
        else backends = {ma_backend_pulseaudio, ma_backend_alsa};
#endif
        ma_context_config cfg = ma_context_config_init();
        cfg.pulse.pApplicationName = "ShadeTube";
        cfg.alsa.useVerboseDeviceEnumeration = MA_FALSE;
        r->ok = ma_context_init(backends.data(), static_cast<ma_uint32>(backends.size()), &cfg, &r->ctx) == MA_SUCCESS;
        if (r->ok) ST_LOG_INFO("audio", "audio backend: {}", ma_get_backend_name(r->ctx.backend));
        else ST_LOG_ERROR("audio", "no audio backend could be initialised");
        return r;
    }();
    return *c;
}

std::string idToString(const ma_device_id& id) {
    switch (context().ctx.backend) {
    case ma_backend_pulseaudio: return std::string(id.pulse, strnlen(id.pulse, sizeof id.pulse));
    case ma_backend_alsa: return std::string(id.alsa, strnlen(id.alsa, sizeof id.alsa));
    case ma_backend_null: return std::to_string(id.nullbackend);
    case ma_backend_coreaudio: return std::string(id.coreaudio, strnlen(id.coreaudio, sizeof id.coreaudio));
    case ma_backend_aaudio: return std::to_string(id.aaudio);
    default: return {};
    }
}

bool personalName(const std::string& id, const std::string& name) {
    auto has = [](const std::string& s, const char* what) {
        std::string lower = s;
        for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return lower.find(what) != std::string::npos;
    };
    return id.starts_with("bluez") || has(name, "headphone") || has(name, "headset") || has(name, "earphone") ||
           has(name, "airpods") || has(name, "buds") || has(name, "kulakl");
}

struct DeviceEntry {
    ma_device_id id{};
    std::string idText, name;
    bool isDefault = false;
    uint32_t rate = 0;   // the native rate, when the backend says
};

std::vector<DeviceEntry> listDevices(bool withRates) {
    std::vector<DeviceEntry> out;
    Context& c = context();
    if (!c.ok) return out;
    std::lock_guard lock(c.mutex);
    ma_device_info* infos = nullptr;
    ma_uint32 count = 0;
    if (ma_context_get_devices(&c.ctx, &infos, &count, nullptr, nullptr) != MA_SUCCESS) return out;
    for (ma_uint32 i = 0; i < count; ++i) {
        DeviceEntry e;
        e.id = infos[i].id;
        e.idText = idToString(infos[i].id);
        e.name = infos[i].name;
        e.isDefault = infos[i].isDefault != MA_FALSE;
        out.push_back(std::move(e));
    }
    if (withRates) {
        for (auto& e : out) {
            ma_device_info info{};
            if (ma_context_get_device_info(&c.ctx, ma_device_type_playback, &e.id, &info) != MA_SUCCESS) continue;
            for (ma_uint32 k = 0; k < info.nativeDataFormatCount; ++k)
                if (info.nativeDataFormats[k].sampleRate) {
                    e.rate = info.nativeDataFormats[k].sampleRate;
                    break;
                }
        }
    }
    return out;
}

} // namespace

// ---- the device and its callback -------------------------------------------------------------------------------------

struct MiniaudioOutput::Impl {
    ma_device device{};
    bool inited = false;
    void* event = nullptr;   // the output's event (set after the callback took audio)
    void* wake = nullptr;    // the engine's wake event (device notifications)
    // SPSC ring of interleaved frames: the engine writes (releaseBuffer), the callback reads.
    std::vector<float> ring;
    uint32_t capacity = 0, channels = 0;
    std::atomic<uint64_t> written{0}, read{0};
    std::atomic<bool> stopping{false};   // our own stop / close: a stopped notification then is not a loss
    std::atomic<bool> lost{false};
    std::atomic<bool> changed{false};
    std::atomic<uint64_t> underruns{0};

    static void onData(ma_device* d, void* output, const void*, ma_uint32 frames) {
        auto* self = static_cast<Impl*>(d->pUserData);
        auto* out = static_cast<float*>(output);
        const uint64_t r = self->read.load(std::memory_order_relaxed);
        const uint64_t w = self->written.load(std::memory_order_acquire);
        const uint32_t ch = self->channels;
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(frames, w - r));
        uint32_t idx = static_cast<uint32_t>(r % self->capacity);
        const uint32_t first = std::min(n, self->capacity - idx);
        std::memcpy(out, self->ring.data() + size_t(idx) * ch, size_t(first) * ch * sizeof(float));
        if (n > first) std::memcpy(out + size_t(first) * ch, self->ring.data(), size_t(n - first) * ch * sizeof(float));
        if (n < frames) {
            std::memset(out + size_t(n) * ch, 0, size_t(frames - n) * ch * sizeof(float));
            if (w > r || n == 0) self->underruns.fetch_add(1, std::memory_order_relaxed);
        }
        self->read.store(r + n, std::memory_order_release);
        plat::setEvent(self->event);
    }

    static void onNotification(const ma_device_notification* n) {
        auto* self = static_cast<Impl*>(n->pDevice->pUserData);
        switch (n->type) {
        case ma_device_notification_type_stopped:
            if (self->stopping.load()) return;
            self->lost.store(true);   // the device went away under the stream
            self->changed.store(true);
            plat::setEvent(self->wake);
            break;
        case ma_device_notification_type_rerouted:   // the server moved the stream to another device
            self->changed.store(true);
            plat::setEvent(self->wake);
            break;
        default: break;
        }
    }
};

void MiniaudioOutput::simulateOutage(bool on) { g_outage.store(on); }

MiniaudioOutput::MiniaudioOutput(void* wakeEvent) : wakeEvent_(wakeEvent) {
    outageWindow();   // its clock starts with the first output
    event_ = plat::createEvent(false);
    context();
}

MiniaudioOutput::~MiniaudioOutput() {
    close();
    plat::closeEvent(event_);
}

bool MiniaudioOutput::isDeviceLost(HRESULT hr) {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING || hr == E_NOTFOUND;
}

bool MiniaudioOutput::isOpen() const { return impl_ != nullptr; }

std::string MiniaudioOutput::backendName() {
    Context& c = context();
    return c.ok ? ma_get_backend_name(c.ctx.backend) : "";
}

void MiniaudioOutput::setPreferredDevice(std::wstring id) { preferred_ = std::move(id); }

uint32_t MiniaudioOutput::mixRate() {
    const std::string preferred = toUtf8(preferred_);
    uint32_t def = 0, pref = 0;
    bool prefPresent = false;
    for (const auto& d : listDevices(true)) {
        if (d.isDefault) def = d.rate;
        if (!preferred.empty() && d.idText == preferred) {
            pref = d.rate;
            prefPresent = true;
        }
    }
    const uint32_t rate = prefPresent ? pref : def;
    // The null backend (and a server that does not say): 48 kHz, what PipeWire and most sinks run at.
    return rate ? rate : 48000;
}

HRESULT MiniaudioOutput::open(uint32_t sampleRate, uint32_t channels) {
    close();
    Context& c = context();
    if (!c.ok) return E_NOTFOUND;
    if (outageNow()) return AUDCLNT_E_DEVICE_IN_USE;
    // The preferred device while it is present, else the default.
    const std::string preferred = toUtf8(preferred_);
    std::optional<DeviceEntry> chosen;
    std::optional<DeviceEntry> fallbackDefault;
    for (auto& d : listDevices(false)) {
        if (!preferred.empty() && d.idText == preferred) chosen = d;
        if (d.isDefault) fallbackDefault = d;
    }
    if (!preferred.empty() && !chosen) ST_LOG_INFO("audio", "the chosen output device is not available: using the default device");
    followDefault_ = !chosen;

    auto impl = std::make_unique<Impl>();
    impl->event = event_;
    impl->wake = wakeEvent_;
    impl->channels = channels;
    impl->capacity = std::max<uint32_t>(sampleRate * kRingMs / 1000, 256);
    impl->ring.assign(size_t(impl->capacity) * channels, 0.f);

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.pDeviceID = chosen ? &chosen->id : nullptr;   // null: the server's default (pulse moves it along)
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = channels;
    cfg.sampleRate = sampleRate;
    cfg.periodSizeInMilliseconds = kPeriodMs;
    cfg.periods = 3;
    cfg.performanceProfile = ma_performance_profile_low_latency;
    cfg.noPreSilencedOutputBuffer = MA_TRUE;   // onData writes every frame
    cfg.noClip = MA_TRUE;                      // the engine's limiter already keeps it in range
    cfg.noFixedSizedCallback = MA_TRUE;
    cfg.dataCallback = &Impl::onData;
    cfg.notificationCallback = &Impl::onNotification;
    cfg.pUserData = impl.get();
    cfg.pulse.pStreamNamePlayback = "ShadeTube";
    ma_result r;
    {
        std::lock_guard lock(c.mutex);
        r = ma_device_init(&c.ctx, &cfg, &impl->device);
    }
    if (r != MA_SUCCESS) {
        ST_LOG_WARN("audio", "audio device open failed: {} ({} Hz, {} ch)", ma_result_description(r), sampleRate, channels);
        return r == MA_DEVICE_TYPE_NOT_SUPPORTED || r == MA_NO_DEVICE ? E_NOTFOUND : AUDCLNT_E_DEVICE_IN_USE;
    }
    impl->inited = true;

    // What it opened: the chosen device, else the default (its name as the backend reports it).
    std::wstring id, name;
    if (chosen) {
        id = toWide(chosen->idText);
        name = toWide(chosen->name);
    } else if (fallbackDefault) {
        id = toWide(fallbackDefault->idText);
        name = toWide(fallbackDefault->name);
    }
    if (name.empty()) {
        char buf[256] = {};
        if (ma_device_get_name(&impl->device, ma_device_type_playback, buf, sizeof buf, nullptr) == MA_SUCCESS) name = toWide(buf);
    }
    if (id.empty()) id = name;
    deviceId_ = id;
    deviceName_ = name;
    deviceHeadphones_ = personalName(toUtf8(id), toUtf8(name));

    const ma_device& dev = impl->device;
    const uint32_t internalRate = dev.playback.internalSampleRate ? dev.playback.internalSampleRate : sampleRate;
    const uint64_t internalFrames = uint64_t(dev.playback.internalPeriodSizeInFrames) * std::max<ma_uint32>(1, dev.playback.internalPeriods);
    latencyFrames_ = static_cast<uint32_t>(internalFrames * sampleRate / internalRate);
    sampleRate_ = sampleRate;
    channels_ = channels;
    bufferFrames_ = impl->capacity;
    info_ = {};
    info_.bits = info_.validBits = 32;
    info_.floatFormat = true;
    impl_ = std::move(impl);
    nextPreferredCheck_ = plat::tickMs() + kPreferredCheckMs;
    ST_LOG_INFO("audio", "{} open: {} Hz, {} ch on \"{}\", ring {} frames, device {} Hz period {} x {}, latency {} frames",
                ma_get_backend_name(c.ctx.backend), sampleRate, channels, toUtf8(deviceName_), bufferFrames_, internalRate,
                dev.playback.internalPeriodSizeInFrames, dev.playback.internalPeriods, latencyFrames_);
    return S_OK;
}

void MiniaudioOutput::close() {
    if (impl_) {
        impl_->stopping.store(true);
        if (impl_->inited) {
            if (impl_->underruns.load()) ST_LOG_DEBUG("audio", "output closed after {} underruns", impl_->underruns.load());
            ma_device_uninit(&impl_->device);
        }
        impl_.reset();
    }
    running_ = false;
    sampleRate_ = channels_ = bufferFrames_ = latencyFrames_ = 0;
}

HRESULT MiniaudioOutput::start() {
    if (!impl_) return E_UNEXPECTED;
    impl_->stopping.store(false);
    const ma_result r = ma_device_start(&impl_->device);
    running_ = r == MA_SUCCESS;
    return running_ ? S_OK : AUDCLNT_E_DEVICE_INVALIDATED;
}

HRESULT MiniaudioOutput::stop() {
    if (!impl_) return S_OK;
    impl_->stopping.store(true);
    const ma_result r = ma_device_stop(&impl_->device);   // the callback has returned for good when this does
    running_ = false;
    impl_->read.store(impl_->written.load());              // what is still queued is dropped (WASAPI's Reset)
    return r == MA_SUCCESS || r == MA_INVALID_OPERATION ? S_OK : AUDCLNT_E_DEVICE_INVALIDATED;
}

HRESULT MiniaudioOutput::padding(uint32_t& frames) {
    frames = 0;
    if (!impl_) return E_UNEXPECTED;
    if (outageNow() || impl_->lost.load()) return AUDCLNT_E_DEVICE_INVALIDATED;
    frames = static_cast<uint32_t>(impl_->written.load(std::memory_order_relaxed) - impl_->read.load(std::memory_order_acquire));
    return S_OK;
}

HRESULT MiniaudioOutput::getBuffer(uint32_t frames, float*& data) {
    data = nullptr;
    if (!impl_) return E_UNEXPECTED;
    stage_.resize(size_t(frames) * channels_);
    data = stage_.data();
    return S_OK;
}

HRESULT MiniaudioOutput::releaseBuffer(uint32_t frames) {
    if (!impl_) return E_UNEXPECTED;
    Impl& d = *impl_;
    const uint64_t w = d.written.load(std::memory_order_relaxed);
    const uint32_t ch = channels_;
    frames = std::min<uint32_t>(frames, static_cast<uint32_t>(stage_.size() / std::max<uint32_t>(1, ch)));
    const uint32_t idx = static_cast<uint32_t>(w % d.capacity);
    const uint32_t first = std::min(frames, d.capacity - idx);
    std::memcpy(d.ring.data() + size_t(idx) * ch, stage_.data(), size_t(first) * ch * sizeof(float));
    if (frames > first) std::memcpy(d.ring.data(), stage_.data() + size_t(first) * ch, size_t(frames - first) * ch * sizeof(float));
    d.written.store(w + frames, std::memory_order_release);
    return S_OK;
}

bool MiniaudioOutput::takeDeviceChanged() {
    if (impl_ && impl_->changed.exchange(false)) return true;
    // The preferred device came back while the default plays instead (no hot-plug event from miniaudio: a look every
    // few seconds while that is the case).
    if (impl_ && followDefault_ && !preferred_.empty() && plat::tickMs() >= nextPreferredCheck_) {
        nextPreferredCheck_ = plat::tickMs() + kPreferredCheckMs;
        const std::string preferred = toUtf8(preferred_);
        for (const auto& d : listDevices(false))
            if (d.idText == preferred) return true;
    }
    return false;
}

std::vector<MiniaudioOutput::Endpoint> MiniaudioOutput::endpoints(std::wstring& defaultId) {
    std::vector<Endpoint> out;
    defaultId.clear();
    for (const auto& d : listDevices(false)) {
        Endpoint e;
        e.id = toWide(d.idText);
        e.name = toWide(d.name.empty() ? d.idText : d.name);
        e.headphones = personalName(d.idText, d.name);
        if (d.isDefault) defaultId = e.id;
        out.push_back(std::move(e));
    }
    return out;
}

} // namespace st::audio
