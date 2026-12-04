// Headphones and Bluetooth on macOS (see AudioFocus.h): a Core Audio watcher.
//
// A device is an output-capable Core Audio device, its id the device's UID (what the audio engine's miniaudio output
// calls it). personal: it sits on Bluetooth (AirPods, a headset), its output data source is the headphone jack
// ('hdpn'), or its name says headphones / a headset. Pulling headphones out of the jack keeps the built-in device and
// switches its data source to the speakers: that is reported as the personal device going away (StateChanged, inactive)
// and plugging them back in as its return, as on Linux.
//
// Property listeners (blocks) on the system object (the device list, the default output) and on each device's output
// data source. Core Audio runs them on a private serial queue, which is the "watcher thread" events are reported on; a
// mutex keeps the state, which the constructor and setPreferred touch from other threads. ~Watcher turns the listeners
// off, removes them without holding the mutex (Core Audio may wait for a listener in progress, and listeners take it),
// then empties the queue before the state goes away. Calls: macOS has no public API that tells a call started (no
// CallStarted / CallEnded), and optOut has nothing to opt out of.
#include "app/AudioFocus.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace st::app::audiofocus {

namespace {

constexpr char kTag[] = "audiofocus";

AudioObjectPropertyAddress address(AudioObjectPropertySelector selector,
                                   AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return {selector, scope, kAudioObjectPropertyElementMain};
}

template <class T>
bool get(AudioObjectID object, const AudioObjectPropertyAddress& a, T& out) {
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(object, &a, 0, nullptr, &size, &out) == noErr && size == sizeof(T);
}

std::string stringProperty(AudioObjectID object, AudioObjectPropertySelector selector) {
    CFStringRef s = nullptr;
    if (!get(object, address(selector), s) || !s) return {};
    char buf[512] = {};
    const bool ok = CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
    CFRelease(s);
    return ok ? buf : std::string();
}

bool hasOutput(AudioObjectID device) {
    const AudioObjectPropertyAddress a = address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
    UInt32 size = 0;
    return AudioObjectGetPropertyDataSize(device, &a, 0, nullptr, &size) == noErr && size > 0;
}

std::vector<AudioObjectID> outputDevices() {
    const AudioObjectPropertyAddress a = address(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size) != noErr) return {};
    std::vector<AudioObjectID> all(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, all.data()) != noErr) return {};
    all.resize(size / sizeof(AudioObjectID));
    std::erase_if(all, [](AudioObjectID d) { return !hasOutput(d); });
    return all;
}

AudioObjectID defaultOutput() {
    AudioObjectID d = kAudioObjectUnknown;
    get(kAudioObjectSystemObject, address(kAudioHardwarePropertyDefaultOutputDevice), d);
    return d;
}

bool personal(AudioObjectID device) {
    UInt32 transport = 0;
    if (get(device, address(kAudioDevicePropertyTransportType), transport) &&
        (transport == kAudioDeviceTransportTypeBluetooth || transport == kAudioDeviceTransportTypeBluetoothLE))
        return true;
    UInt32 source = 0;
    if (get(device, address(kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput), source) && source == 'hdpn')
        return true;
    std::string name = stringProperty(device, kAudioObjectPropertyName);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* what : {"headphone", "headset", "earphone", "airpods", "buds", "kulakl"})
        if (name.find(what) != std::string::npos) return true;
    return false;
}

struct Known {
    std::string uid;
    bool personal = false;
};

} // namespace

struct Watcher::Impl {
    std::function<void(const Event&)> sink;
    std::mutex mutex;
    std::wstring preferred;
    std::map<AudioObjectID, Known> devices;   // the output devices, as last seen
    AudioObjectID defaultDevice = kAudioObjectUnknown;
    std::atomic<bool> running{false};   // false: a listener that still runs does nothing
    dispatch_queue_t queue = dispatch_queue_create("io.github.shadesofdeath.ShadeTube.audiofocus", DISPATCH_QUEUE_SERIAL);
    AudioObjectPropertyListenerBlock onDevices = nullptr, onDefault = nullptr;
    // One block per device: a listener block isn't told which object changed.
    std::map<AudioObjectID, AudioObjectPropertyListenerBlock> onDataSource;

    void report(const Event& e) {
        if (sink) sink(e);
    }

    Device device(AudioObjectID id) const {
        const auto it = devices.find(id);
        return it == devices.end() ? Device{} : Device{toWide(it->second.uid), it->second.personal};
    }

    bool preferredPresent() const {
        if (preferred.empty()) return false;
        const std::string want = toUtf8(preferred);
        return std::any_of(devices.begin(), devices.end(), [&](const auto& d) { return d.second.uid == want; });
    }

    // (mutex held; on the queue, or in the constructor before any listener can run: no data-source listener is in
    // progress meanwhile, since they all run on the same serial queue)
    void watchDataSource(AudioObjectID id, bool on) {
        const AudioObjectPropertyAddress a = address(kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput);
        if (on) {
            if (onDataSource.count(id) || !AudioObjectHasProperty(id, &a)) return;
            AudioObjectPropertyListenerBlock b = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) {
                dataSourceChanged(id);
            });
            if (AudioObjectAddPropertyListenerBlock(id, &a, queue, b) == noErr) onDataSource[id] = b;
            else Block_release(b);
        } else if (const auto it = onDataSource.find(id); it != onDataSource.end()) {
            AudioObjectRemovePropertyListenerBlock(id, &a, queue, it->second);
            Block_release(it->second);
            onDataSource.erase(it);
        }
    }

    // The device list again: what came, what went (mutex held).
    void rescan(bool report) {
        const std::vector<AudioObjectID> now = outputDevices();
        for (auto it = devices.begin(); it != devices.end();) {
            if (std::find(now.begin(), now.end(), it->first) != now.end()) {
                ++it;
                continue;
            }
            const Device gone{toWide(it->second.uid), it->second.personal};
            watchDataSource(it->first, false);
            it = devices.erase(it);
            if (report) this->report({Event::Kind::StateChanged, gone, false});
        }
        for (AudioObjectID id : now) {
            if (devices.count(id)) continue;
            Known k{stringProperty(id, kAudioDevicePropertyDeviceUID), personal(id)};
            if (k.uid.empty()) continue;
            devices[id] = k;
            watchDataSource(id, true);
            if (report) this->report({Event::Kind::StateChanged, {toWide(k.uid), k.personal}, true});
        }
    }

    // The listeners (on the queue).
    void devicesChanged() {
        std::lock_guard lock(mutex);
        if (running) rescan(true);
    }

    void defaultChanged() {
        std::lock_guard lock(mutex);
        if (!running) return;
        const AudioObjectID d = defaultOutput();
        if (d == defaultDevice) return;
        defaultDevice = d;
        if (!devices.count(d)) rescan(true);   // the new default may be ahead of the list's own change
        report({Event::Kind::DefaultChanged, device(d), true});
    }

    // The headphone jack: the same device switched between headphones and speakers.
    void dataSourceChanged(AudioObjectID id) {
        std::lock_guard lock(mutex);
        const auto it = devices.find(id);
        if (!running || it == devices.end()) return;
        const bool now = personal(id);
        if (now == it->second.personal) return;
        it->second.personal = now;
        report({Event::Kind::StateChanged, {toWide(it->second.uid), true}, now});
    }
};

Watcher::Watcher(std::function<void(const Event&)> sink, std::wstring preferred, bool) : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    d.sink = std::move(sink);
    d.preferred = std::move(preferred);
    std::lock_guard lock(d.mutex);
    d.rescan(false);
    d.defaultDevice = defaultOutput();
    const AudioObjectPropertyAddress list = address(kAudioHardwarePropertyDevices);
    const AudioObjectPropertyAddress def = address(kAudioHardwarePropertyDefaultOutputDevice);
    Impl* self = &d;
    d.onDevices = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) { self->devicesChanged(); });
    d.onDefault = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) { self->defaultChanged(); });
    d.running = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &list, d.queue, d.onDevices) == noErr &&
                AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &def, d.queue, d.onDefault) == noErr;
    if (!d.running) ST_LOG_WARN(kTag, "Core Audio listeners not added: headphone events are off");
    ST_LOG_INFO(kTag, "Core Audio: {} output device(s), the default {}", d.devices.size(),
                d.device(d.defaultDevice).personal ? "personal" : "not personal");
    d.report({Event::Kind::Init, d.device(d.defaultDevice), d.preferredPresent()});
}

Watcher::~Watcher() {
    Impl& d = *impl_;
    std::map<AudioObjectID, AudioObjectPropertyListenerBlock> sources;
    {
        std::lock_guard lock(d.mutex);
        d.running = false;              // from here on a listener changes nothing, so no data-source listener is added
        sources.swap(d.onDataSource);
    }
    // Without the mutex: Core Audio may wait for a listener in progress, and that one takes the mutex.
    const AudioObjectPropertyAddress list = address(kAudioHardwarePropertyDevices);
    const AudioObjectPropertyAddress def = address(kAudioHardwarePropertyDefaultOutputDevice);
    const AudioObjectPropertyAddress source = address(kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput);
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &list, d.queue, d.onDevices);
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &def, d.queue, d.onDefault);
    for (const auto& [id, block] : sources) AudioObjectRemovePropertyListenerBlock(id, &source, d.queue, block);
    // A listener Core Audio queued before the removal runs (and returns at once) before Impl is freed.
    dispatch_sync_f(d.queue, nullptr, [](void*) {});
    for (const auto& [id, block] : sources) Block_release(block);
    Block_release(d.onDevices);
    Block_release(d.onDefault);
    dispatch_release(d.queue);
}

void Watcher::setPreferred(std::wstring id) {
    Impl& d = *impl_;
    std::lock_guard lock(d.mutex);
    const bool changed = d.preferred != id;
    d.preferred = std::move(id);
    // As on Windows / Linux: the rules learn whether the newly picked device is present.
    if (changed && d.running) d.report({Event::Kind::Init, d.device(d.defaultDevice), d.preferredPresent()});
}

void Watcher::setOptOut(bool) {}

bool Watcher::running() const { return impl_->running.load(); }

} // namespace st::app::audiofocus
