// Song recognition capture on Android (see Capture.h): the microphone through AAudio. System sound would need
// MediaProjection's screen-capture consent; Android has no plain loopback, so the UI offers the microphone only.
//
// RECORD_AUDIO is asked for at the first start (MainActivity.requestMicPermission): that start reports AccessDenied
// and the UI's "Tekrar dene" listens once it is granted. The stream asks for 16 kHz mono float; whatever AAudio
// gives instead goes through deliver()'s conversion. Reads are 20 ms; a disconnected stream (a headset mic going away)
// reopens on the current default, retried for 4 s like on the other platforms.
#include "recognize/Capture.h"

#include "audio/Platform.h"
#include "core/Android.h"
#include "core/Log.h"
#include "recognize/Signature.h"

#include <aaudio/AAudio.h>

#include <chrono>

namespace st::recognize {

namespace {

constexpr char kTag[] = "recognize";

} // namespace

struct Capture::Device {
    AAudioStream* stream = nullptr;
    int32_t rate = 0, channels = 0;

    ~Device() { close(); }
    aaudio_result_t open() {
        close();
        AAudioStreamBuilder* b = nullptr;
        if (const auto r = AAudio_createStreamBuilder(&b); r != AAUDIO_OK) return r;
        AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setChannelCount(b, 1);
        AAudioStreamBuilder_setSampleRate(b, static_cast<int32_t>(kSampleRate));
        AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
        // The least processing that every device supports (no noise suppression eating the music).
        AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
        aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
        AAudioStreamBuilder_delete(b);
        if (r != AAUDIO_OK) {
            stream = nullptr;
            return r;
        }
        rate = AAudioStream_getSampleRate(stream);
        channels = AAudioStream_getChannelCount(stream);
        if (AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_FLOAT) r = AAUDIO_ERROR_INVALID_FORMAT;
        else r = AAudioStream_requestStart(stream);
        if (r != AAUDIO_OK) close();
        return r;
    }
    void close() {
        if (!stream) return;
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
        stream = nullptr;
    }
};

bool Capture::outputHeldExclusively() { return false; }

bool Capture::start(Source source) {
    stop();
    source_ = Source::Microphone;   // the only source here (see the top)
    (void)source;
    error_ = CaptureError::None;
    level_ = 0;
    reopened_ = 0;
    ownIncluded_ = false;
    {
        std::lock_guard lock(mutex_);
        out_.clear();
    }
    if (!android::callBool("hasMicPermission", "()Z")) {
        ST_LOG_INFO(kTag, "no microphone permission yet: asking for it");
        android::callVoid("requestMicPermission", "()V");
        error_ = CaptureError::AccessDenied;
        return false;
    }
    newConversion();
    auto d = std::make_shared<Device>();
    if (const auto r = d->open(); r != AAUDIO_OK) {
        ST_LOG_WARN(kTag, "the microphone can't be captured ({})", AAudio_convertResultToText(r));
        error_ = r == AAUDIO_ERROR_NO_SERVICE || r == AAUDIO_ERROR_UNAVAILABLE ? CaptureError::NoDevice : CaptureError::Failed;
        return false;
    }
    ST_LOG_INFO(kTag, "microphone open: {} Hz, {} channel(s)", d->rate, d->channels);
    thread_ = std::jthread([this, d](std::stop_token st) {
        audio::plat::setThreadName("st-capture");
        run(st, d);
    });
    return true;
}

void Capture::stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();   // seen after the read in progress (20 ms at most)
    thread_.join();
    level_ = 0;
}

void Capture::run(std::stop_token st, std::shared_ptr<Device> d) {
    std::vector<float> buffer;
    auto lastOk = std::chrono::steady_clock::now();
    while (!st.stop_requested()) {
        if (d->stream) {
            const int32_t frames = std::max<int32_t>(1, d->rate / 50);
            buffer.resize(static_cast<size_t>(frames) * static_cast<size_t>(d->channels));
            const aaudio_result_t n = AAudioStream_read(d->stream, buffer.data(), frames, 100'000'000);   // 100 ms
            if (n >= 0) {
                if (n > 0) deliver(buffer.data(), static_cast<uint32_t>(n), static_cast<uint32_t>(d->channels),
                                   static_cast<uint32_t>(d->rate), false);
                lastOk = std::chrono::steady_clock::now();
                continue;
            }
            ST_LOG_INFO(kTag, "the capture stopped ({}): reopening", AAudio_convertResultToText(n));
            d->close();
        }
        if (d->open() == AAUDIO_OK) {
            ++reopened_;
            lastOk = std::chrono::steady_clock::now();
            newDeviceFormat();
            continue;
        }
        if (std::chrono::steady_clock::now() - lastOk > std::chrono::seconds(4)) {
            ST_LOG_WARN(kTag, "no microphone to capture any more");
            error_ = CaptureError::NoDevice;
            break;
        }
        for (int i = 0; i < 25 && !st.stop_requested(); ++i) audio::plat::sleepMs(10);
    }
    d->close();
}

} // namespace st::recognize
