#pragma once
// Headphones, Bluetooth and calls (docs/DEVELOPMENT.md, "Headphones, Bluetooth and calls").
//
// - Output lost: when the device ShadeTube plays on goes away (unplugged, switched off, a Bluetooth headset out of
//   range) or Windows' default output moves away from headphones / a headset / a Bluetooth device while it is followed,
//   playback pauses instead of going on through the speakers (Settings::pauseOnDeviceLoss, on by default). With
//   Settings::resumeOnDeviceReturn (off by default) it plays again when that device is back within 30 minutes, as long
//   as nothing else started or paused playback meanwhile. Plugging headphones in never pauses.
// - Calls: Windows tells apps that registered for it when a communications stream starts and ends (Teams, Zoom, Discord
//   calls; IAudioSessionManager2::RegisterDuckNotification). Settings::callAction "duck" lowers the volume during the
//   call, "pause" pauses and plays again afterwards (only when it was ShadeTube that paused), "none" leaves it to
//   Windows' own Communications setting. Windows only reports calls while that setting is not "Do nothing"; with duck /
//   pause ShadeTube opts its session out of Windows' attenuation (IAudioSessionControl2::SetDuckingPreference) so the
//   two don't stack.
//
// This is a hook of its own, separate from the audio engine's device handling (audio/WasapiOutput's notifier reopens
// the stream on the new device; this one only decides about pause / resume / volume). Rules is the pure decision part
// (tests feed it fake events); Watcher is the COM side on a thread of its own (MTA, as Windows wants for session
// notifications) that reports events through a callback on that thread (AudioFocus_win.cpp); on Linux it is a PulseAudio
// client that reports sinks coming and going, the default sink moving, a sink switching between headphone and speaker
// ports, and "phone" role streams as calls (AudioFocus_linux.cpp). Standalone (core + the platform audio API).
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

namespace st::app::audiofocus {

enum class CallMode { Nothing, Duck, Pause };
CallMode callModeFromSetting(const std::string& value);   // "duck" | "pause" | anything else = Nothing
const char* settingValue(CallMode m);

// A render endpoint. personal: headphones, a headset or handset (EndpointFormFactor), or a Bluetooth device.
struct Device {
    std::wstring id;
    bool personal = false;
};

enum class Action { None, Pause, Resume, Duck, Unduck };
const char* actionName(Action a);

// The decisions. Times are milliseconds of any monotonic clock. `playing`: the player plays (or buffers); `paused`: it
// is paused with something loaded (what a resume continues).
class Rules {
public:
    struct Options {
        bool pauseOnLoss = true;
        bool resumeOnReturn = false;
        CallMode calls = CallMode::Nothing;
        int64_t resumeWindowMs = 30 * 60 * 1000;
    };
    Options options;

    // Start (no decision): the Windows default output, the device the user picked ("" = follow the default) and
    // whether that one is present now.
    void init(const Device& defaultDevice, const std::wstring& preferred, bool preferredActive);
    void setPreferred(const std::wstring& id, bool active);   // Ayarlar › Ses changed the output device
    // The device the engine plays on: the preferred one while present, else the default.
    std::wstring inUse() const;
    bool followsDefault() const { return preferred_.empty() || !preferredActive_; }

    Action defaultChanged(const Device& newDefault, bool playing, bool paused, int64_t nowMs);
    Action deviceState(const Device& d, bool active, bool playing, bool paused, int64_t nowMs);
    Action callStarted(bool playing);
    Action callEnded(bool paused);
    // Playback was started / paused by something else (the user, a remote, a command): nothing is resumed on our
    // behalf any more.
    void userChangedPlayback();

    // State (tests, logs).
    const std::wstring& pausedFor() const { return pausedFor_; }   // "" = no resume pending
    bool ducked() const { return ducked_; }
    bool pausedForCall() const { return callPaused_; }

private:
    bool personal(const std::wstring& id) const;
    void learn(const Device& d);
    Action lost(const std::wstring& id, bool playing, int64_t nowMs);
    Action returned(const std::wstring& id, bool paused, int64_t nowMs);

    Device default_;
    std::wstring preferred_;
    bool preferredActive_ = false;
    std::unordered_map<std::wstring, bool> personal_;   // id -> personal, as last seen
    std::wstring previous_;         // the device in use before the default last moved
    int64_t switchedAt_ = 0;
    std::wstring pausedFor_;
    int64_t pausedAt_ = 0;
    bool ducked_ = false;
    bool callPaused_ = false;
};

// The COM side. Events are reported on the watcher's own thread (post them to the UI thread there).
class Watcher {
public:
    struct Event {
        enum class Kind { Init, DefaultChanged, StateChanged, CallStarted, CallEnded } kind = Kind::Init;
        Device device;          // Init / DefaultChanged: the default device; StateChanged: that device
        bool active = false;    // StateChanged: the device is active now; Init: the preferred device is present
    };
    // `preferred`: the device picked in Ayarlar ("" = the default). `optOut`: opt ShadeTube's sessions out of Windows'
    // own call attenuation (the call setting is duck / pause).
    Watcher(std::function<void(const Event&)> sink, std::wstring preferred, bool optOut);
    ~Watcher();
    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;
    void setPreferred(std::wstring id);   // re-registers the call notification on the device in use
    void setOptOut(bool optOut);
    bool running() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace st::app::audiofocus
