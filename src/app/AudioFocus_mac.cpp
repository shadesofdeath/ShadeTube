// Headphones and Bluetooth on macOS (see AudioFocus.h): a Core Audio watcher.
//
// A device is an output-capable Core Audio device, its id the device's UID (what the audio engine's miniaudio output
// calls it). personal: it sits on Bluetooth (AirPods, a headset), its output data source is the headphone jack
// ('hdpn'), or its name says headphones / a headset. Pulling headphones out of the jack keeps the built-in device and
// switches its data source to the speakers: that is reported as the personal device going away (StateChanged, inactive)
// and plugging them back in as its return, as on Linux.
//
// Property listeners on the system object (the device list, the default output) and on each device's output data
// source. Core Audio calls them on a thread of its own, which is the "watcher thread" events are reported on; a mutex
// keeps the state. Calls: macOS has no public API that tells a call started (no CallStarted / CallEnded), and optOut has
// nothing to opt out of.
#include "app/AudioFocus.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <CoreAudio/CoreAudio.h>

#include <algorithm>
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
    bool running = false;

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

    void watchDataSource(AudioObjectID id, bool on) {
        const AudioObjectPropertyAddress a = address(kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput);
        if (!AudioObjectHasProperty(id, &a)) return;
        if (on) AudioObjectAddPropertyListener(id, &a, &Impl::onDataSource, this);
        else AudioObjectRemovePropertyListener(id, &a, &Impl::onDataSource, this);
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

    static OSStatus onDevices(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* user) {
        auto* self = static_cast<Impl*>(user);
        std::lock_guard lock(self->mutex);
        if (self->running) self->rescan(true);
        return noErr;
    }

    static OSStatus onDefault(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* user) {
        auto* self = static_cast<Impl*>(user);
        std::lock_guard lock(self->mutex);
        if (!self->running) return noErr;
        const AudioObjectID d = defaultOutput();
        if (d == self->defaultDevice) return noErr;
        self->defaultDevice = d;
        if (!self->devices.count(d)) self->rescan(true);   // the new default may be ahead of the list's own change
        self->report({Event::Kind::DefaultChanged, self->device(d), true});
        return noErr;
    }

    // The headphone jack: the same device switched between headphones and speakers.
    static OSStatus onDataSource(AudioObjectID id, UInt32, const AudioObjectPropertyAddress*, void* user) {
        auto* self = static_cast<Impl*>(user);
        std::lock_guard lock(self->mutex);
        const auto it = self->devices.find(id);
        if (!self->running || it == self->devices.end()) return noErr;
        const bool now = personal(id);
        if (now == it->second.personal) return noErr;
        it->second.personal = now;
        self->report({Event::Kind::StateChanged, {toWide(it->second.uid), true}, now});
        return noErr;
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
    d.running = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &list, &Impl::onDevices, &d) == noErr &&
                AudioObjectAddPropertyListener(kAudioObjectSystemObject, &def, &Impl::onDefault, &d) == noErr;
    if (!d.running) ST_LOG_WARN(kTag, "Core Audio listeners not added: headphone events are off");
    ST_LOG_INFO(kTag, "Core Audio: {} output device(s), the default {}", d.devices.size(),
                d.device(d.defaultDevice).personal ? "personal" : "not personal");
    d.report({Event::Kind::Init, d.device(d.defaultDevice), d.preferredPresent()});
}

Watcher::~Watcher() {
    Impl& d = *impl_;
    const AudioObjectPropertyAddress list = address(kAudioHardwarePropertyDevices);
    const AudioObjectPropertyAddress def = address(kAudioHardwarePropertyDefaultOutputDevice);
    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &list, &Impl::onDevices, &d);
    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &def, &Impl::onDefault, &d);
    std::lock_guard lock(d.mutex);   // a listener in progress finishes first
    for (const auto& [id, known] : d.devices) d.watchDataSource(id, false);
    d.running = false;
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

bool Watcher::running() const { return impl_->running; }

} // namespace st::app::audiofocus
