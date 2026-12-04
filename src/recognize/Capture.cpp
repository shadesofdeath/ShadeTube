// Song recognition capture (see Capture.h): what every platform shares - the conversion of captured audio to 16 kHz
// mono, the level, the hand-over to the session. The devices: Capture_win.cpp (WASAPI), Capture_linux.cpp (PulseAudio),
// Capture_mac.mm (Core Audio).
#include "recognize/Capture.h"

#include "audio/Platform.h"
#include "audio/Resampler.h"
#include "recognize/Signature.h"

#include <algorithm>
#include <cmath>

namespace st::recognize {

struct Capture::Convert {
    audio::Resampler resampler;
    uint32_t rate = 0;
    std::vector<float> mono, resampled;
    float blockPeak = 0;
    size_t blockSamples = 0;
};

Capture::Capture() : convert_(std::make_unique<Convert>()) {
#ifdef _WIN32
    stopEvent_ = audio::plat::createEvent(true);   // wakes the WASAPI loop (Capture_win.cpp)
#endif
}

Capture::~Capture() {
    stop();
    audio::plat::closeEvent(stopEvent_);
}

void Capture::newConversion() { *convert_ = Convert{}; }

void Capture::newDeviceFormat() { convert_->rate = 0; }   // the new format reconfigures the resampler

const char* captureErrorName(CaptureError e) {
    switch (e) {
    case CaptureError::None: return "none";
    case CaptureError::NoDevice: return "no device";
    case CaptureError::DeviceBusy: return "device busy";
    case CaptureError::AccessDenied: return "access denied";
    case CaptureError::Failed: return "failed";
    }
    return "?";
}

void Capture::take(std::vector<float>& out) {
    std::lock_guard lock(mutex_);
    out.insert(out.end(), out_.begin(), out_.end());
    out_.clear();
}

void Capture::deliver(const float* in, uint32_t frames, uint32_t channels, uint32_t rate, bool silent) {
    auto& c = *convert_;
    if (c.rate != rate) {
        c.rate = rate;
        c.resampler.configure(rate, kSampleRate, 1);
    }
    c.mono.resize(frames);
    if (silent) {
        std::fill(c.mono.begin(), c.mono.end(), 0.f);
    } else {
        const float scale = 1.f / static_cast<float>(std::max<uint32_t>(1, channels));
        for (uint32_t i = 0; i < frames; ++i) {
            float s = 0;
            for (uint32_t ch = 0; ch < channels; ++ch) s += in[static_cast<size_t>(i) * channels + ch];
            c.mono[i] = s * scale;
        }
    }
    c.resampled.clear();
    c.resampler.process(c.mono.data(), c.mono.size(), c.resampled);
    // The level: the peak of each ~32 ms block.
    for (float s : c.resampled) {
        c.blockPeak = std::max(c.blockPeak, std::abs(s));
        if (++c.blockSamples >= 512) {
            level_.store(std::min(1.f, c.blockPeak), std::memory_order_relaxed);
            c.blockPeak = 0;
            c.blockSamples = 0;
        }
    }
    std::lock_guard lock(mutex_);
    out_.insert(out_.end(), c.resampled.begin(), c.resampled.end());
}

} // namespace st::recognize
