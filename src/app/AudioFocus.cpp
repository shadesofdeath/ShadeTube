// Headphones, Bluetooth and calls (see AudioFocus.h): the decision rules (every platform). The watcher is per platform:
// AudioFocus_win.cpp (COM: IMMNotificationClient, duck notifications), AudioFocus_linux.cpp (PulseAudio).
#include "app/AudioFocus.h"

namespace st::app::audiofocus {

CallMode callModeFromSetting(const std::string& value) {
    if (value == "duck") return CallMode::Duck;
    if (value == "pause") return CallMode::Pause;
    return CallMode::Nothing;
}

const char* settingValue(CallMode m) {
    switch (m) {
    case CallMode::Duck: return "duck";
    case CallMode::Pause: return "pause";
    default: return "none";
    }
}

const char* actionName(Action a) {
    switch (a) {
    case Action::Pause: return "pause";
    case Action::Resume: return "resume";
    case Action::Duck: return "duck";
    case Action::Unduck: return "unduck";
    default: return "none";
    }
}

// ---- Rules ----------------------------------------------------------------------------------------------------------

namespace {
constexpr int64_t kSwitchWindowMs = 3000;   // a device reported gone this soon after the default moved off it was ours
}

void Rules::init(const Device& defaultDevice, const std::wstring& preferred, bool preferredActive) {
    learn(defaultDevice);
    default_ = defaultDevice;
    preferred_ = preferred;
    preferredActive_ = !preferred.empty() && preferredActive;
}

void Rules::setPreferred(const std::wstring& id, bool active) {
    preferred_ = id;
    preferredActive_ = !id.empty() && active;
}

std::wstring Rules::inUse() const { return followsDefault() ? default_.id : preferred_; }

bool Rules::personal(const std::wstring& id) const {
    const auto it = personal_.find(id);
    return it != personal_.end() && it->second;
}

void Rules::learn(const Device& d) {
    if (!d.id.empty()) personal_[d.id] = d.personal;
}

Action Rules::lost(const std::wstring& id, bool playing, int64_t nowMs) {
    if (!options.pauseOnLoss || !playing || id.empty()) return Action::None;
    pausedFor_ = id;
    pausedAt_ = nowMs;
    return Action::Pause;
}

Action Rules::returned(const std::wstring& id, bool paused, int64_t nowMs) {
    if (pausedFor_.empty() || pausedFor_ != id) return Action::None;
    const bool inTime = nowMs - pausedAt_ <= options.resumeWindowMs;
    pausedFor_.clear();
    return options.resumeOnReturn && paused && inTime ? Action::Resume : Action::None;
}

Action Rules::defaultChanged(const Device& newDefault, bool playing, bool paused, int64_t nowMs) {
    learn(newDefault);
    const std::wstring before = inUse();
    const bool following = followsDefault();
    default_ = newDefault;
    if (!following || before == newDefault.id) return Action::None;   // the picked device plays: the default is moot
    previous_ = before;
    switchedAt_ = nowMs;
    if (!pausedFor_.empty() && newDefault.id == pausedFor_) return returned(newDefault.id, paused, nowMs);
    // Away from headphones / a headset / Bluetooth to something the room hears: what Android calls "becoming noisy".
    // Headphones to other headphones, or speakers to anything, play on.
    if (personal(before) && !newDefault.personal) return lost(before, playing, nowMs);
    return Action::None;
}

Action Rules::deviceState(const Device& d, bool active, bool playing, bool paused, int64_t nowMs) {
    learn(d);
    const std::wstring before = inUse();
    if (!preferred_.empty() && d.id == preferred_) preferredActive_ = active;
    if (!active) {
        // Ours went away. Windows may move the default first and report the old device after it: a device that played
        // until just now counts too.
        const bool wasOurs = d.id == before || (d.id == previous_ && nowMs - switchedAt_ <= kSwitchWindowMs);
        if (!wasOurs) return Action::None;
        if (!pausedFor_.empty()) return Action::None;   // already paused for it (the default moved first)
        return lost(d.id, playing, nowMs);
    }
    // A device came (back): it plays again only when it is the one in use now (the picked device, or the default).
    if (!pausedFor_.empty() && inUse() == pausedFor_) return returned(pausedFor_, paused, nowMs);
    return Action::None;
}

Action Rules::callStarted(bool playing) {
    switch (options.calls) {
    case CallMode::Duck:
        if (ducked_) return Action::None;
        ducked_ = true;
        return Action::Duck;
    case CallMode::Pause:
        if (!playing || callPaused_) return Action::None;
        callPaused_ = true;
        return Action::Pause;
    default: return Action::None;
    }
}

Action Rules::callEnded(bool paused) {
    // Undoes what the call did, whatever the setting says now.
    if (ducked_) {
        ducked_ = false;
        return Action::Unduck;
    }
    if (callPaused_) {
        callPaused_ = false;
        return paused ? Action::Resume : Action::None;
    }
    return Action::None;
}

void Rules::userChangedPlayback() {
    pausedFor_.clear();
    callPaused_ = false;
}

} // namespace st::app::audiofocus
