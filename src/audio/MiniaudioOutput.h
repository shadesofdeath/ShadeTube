#pragma once
// Linux audio output (internal to st_audio): miniaudio's playback device behind the same interface as WasapiOutput, so
// the engine drives both the same way (AudioEngine.cpp `Output`).
//
// Backends: PulseAudio (also PipeWire's pulse server) first, then ALSA. SHADETUBE_AUDIO_BACKEND picks one: "null"
// (miniaudio's null device: nothing is heard, the clock still runs; every test uses it), "pulse" or "alsa".
//
// Like WASAPI's shared mode: the device runs at its own rate (mixRate(); tracks decode to it, so handoffs stay gapless)
// in 32-bit float. The engine writes into a ~40 ms ring (padding() = frames in it, writable() = the free space); the
// device callback takes from it on miniaudio's thread and signals event() so the engine refills it. latencyFrames() is
// the device's own buffer after the ring. A ring that runs dry plays silence (the engine sees an underrun as a gap).
// Volume stays in the engine.
//
// Devices: the default one, or a preferred one (setPreferredDevice: a pulse sink / ALSA device name) while it is
// present; an unplugged preferred device falls back to the default and is taken again when it comes back (checked
// every few seconds while the default plays instead). A stream the server moved to another device (rerouted), one that
// stopped on its own (device lost) or the preferred device's return set the device-changed flag and wake the engine,
// which reopens on its own thread. Exclusive mode does not exist here (exclusiveWanted() is always false).
//
// Threading: every method on the engine thread, except endpoints() (any thread) and the device callback (miniaudio's
// thread: the ring's read side and atomics only).
#include "audio/Platform.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace st::audio {

class MiniaudioOutput {
public:
    explicit MiniaudioOutput(void* wakeEvent);
    ~MiniaudioOutput();
    MiniaudioOutput(const MiniaudioOutput&) = delete;
    MiniaudioOutput& operator=(const MiniaudioOutput&) = delete;

    enum class Fallback { None, Busy, NotAllowed, Format, Other };
    struct Info {
        bool exclusive = false;
        Fallback fallback = Fallback::None;
        uint32_t bits = 0;
        uint32_t validBits = 0;
        bool floatFormat = false;
    };

    HRESULT open(uint32_t sampleRate, uint32_t channels);
    void close();
    void setPreferredDevice(std::wstring id);   // "" = the default device; takes effect at the next open()
    void setExclusive(bool) {}                   // Windows only
    bool exclusiveWanted() const { return false; }
    uint32_t mixRate();                          // the device's own rate (the preferred one when present); 0 if unknown
    std::vector<uint32_t> exclusiveRates() { return {}; }
    const std::wstring& preferredDevice() const { return preferred_; }
    const std::wstring& deviceId() const { return deviceId_; }
    const std::wstring& deviceName() const { return deviceName_; }
    bool deviceHeadphones() const { return deviceHeadphones_; }
    bool isOpen() const;
    bool running() const { return running_; }
    const Info& info() const { return info_; }

    uint32_t sampleRate() const { return sampleRate_; }
    uint32_t channels() const { return channels_; }
    uint32_t bufferFrames() const { return bufferFrames_; }
    uint32_t latencyFrames() const { return latencyFrames_; }
    void* event() const { return event_; }   // set by the device callback after it took audio
    void signalled() {}

    HRESULT start();
    HRESULT stop();   // stops the device and drops what the ring still holds
    HRESULT padding(uint32_t& frames);
    uint32_t writable(uint32_t padding) const { return bufferFrames_ - std::min(padding, bufferFrames_); }
    HRESULT getBuffer(uint32_t frames, float*& data);
    HRESULT releaseBuffer(uint32_t frames);

    bool takeDeviceChanged();
    static bool isDeviceLost(HRESULT hr);
    static void simulateOutage(bool on);

    struct Endpoint {
        std::wstring id, name;
        bool headphones = false;   // a headphone / headset / Bluetooth device, as far as its name tells
    };
    static std::vector<Endpoint> endpoints(std::wstring& defaultId);
    // The backend in use ("PulseAudio", "ALSA", "Null"), for logs and tests.
    static std::string backendName();

    struct Impl;   // miniaudio's device, its callback state (MiniaudioOutput.cpp)

private:
    void* wakeEvent_;
    void* event_ = nullptr;
    std::unique_ptr<Impl> impl_;
    uint32_t sampleRate_ = 0, channels_ = 0, bufferFrames_ = 0, latencyFrames_ = 0;
    bool running_ = false;
    std::wstring preferred_;
    std::wstring deviceId_, deviceName_;
    bool deviceHeadphones_ = false;
    bool followDefault_ = true;
    uint64_t nextPreferredCheck_ = 0;
    Info info_;
    std::vector<float> stage_;   // getBuffer() hands this out; releaseBuffer() moves it into the ring
};

} // namespace st::audio
