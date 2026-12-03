// Song recognition capture on macOS (see Capture.h): not implemented yet. start() reports NoDevice, so the UI shows
// "no device" instead of listening. TODO: CoreAudio input (microphone) and ScreenCaptureKit / a process tap (system
// sound, macOS 14.4+).
#include "recognize/Capture.h"

#include "core/Log.h"

namespace st::recognize {

struct Capture::Device {};

bool Capture::outputHeldExclusively() { return false; }

bool Capture::start(Source source) {
    stop();
    source_ = source;
    level_ = 0;
    reopened_ = 0;
    error_ = CaptureError::NoDevice;
    ST_LOG_WARN("recognize", "song recognition capture is not available on macOS yet");
    return false;
}

void Capture::stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();
    thread_.join();
    level_ = 0;
}

void Capture::run(std::stop_token, std::shared_ptr<Device>) {}

} // namespace st::recognize
