// Headphones, Bluetooth and calls on macOS (see AudioFocus.h): not implemented yet. The watcher reports Init with the
// default device unknown and stays quiet, like the Linux one without a PulseAudio server.
// TODO: CoreAudio (kAudioHardwarePropertyDefaultOutputDevice, the device's transport type / data source).
#include "app/AudioFocus.h"

#include "core/Log.h"

namespace st::app::audiofocus {

struct Watcher::Impl {};

Watcher::Watcher(std::function<void(const Event&)> sink, std::wstring, bool) : impl_(std::make_unique<Impl>()) {
    ST_LOG_INFO("audiofocus", "macOS: headphone / call events are off");
    if (sink) sink({Event::Kind::Init, {}, false});
}

Watcher::~Watcher() = default;
void Watcher::setPreferred(std::wstring) {}
void Watcher::setOptOut(bool) {}
bool Watcher::running() const { return false; }

} // namespace st::app::audiofocus
