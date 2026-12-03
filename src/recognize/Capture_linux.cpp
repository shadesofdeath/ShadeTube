// Song recognition capture on Linux (see Capture.h): PulseAudio (PipeWire's pulse server too) through libpulse-simple.
//
// System sound: the default sink's monitor ("@DEFAULT_MONITOR@"): everything the output plays, ShadeTube's own
// playback included (ownSoundIncluded(): PulseAudio has no "everything but this process" capture). Microphone: the
// default source. The server converts to what the signature wants (16 kHz mono float), so the samples go straight to
// deliver(). Reads are 20 ms; a read that fails (the device went away, the server restarted) reopens on the current
// default, retried for 4 s like on Windows. A default device that changes while the capture runs is followed by the
// server only when the old one goes away (a listening run lasts seconds).
#include "recognize/Capture.h"

#include "audio/Platform.h"
#include "core/Log.h"
#include "recognize/Signature.h"

#include <pulse/error.h>
#include <pulse/simple.h>

#include <chrono>

namespace st::recognize {

namespace {

constexpr char kTag[] = "recognize";
constexpr uint32_t kReadFrames = kSampleRate / 50;   // 20 ms

const char* sourceName(Source s) { return s == Source::System ? "system sound" : "microphone"; }

CaptureError errorOf(int err) {
    switch (err) {
    case PA_ERR_ACCESS: return CaptureError::AccessDenied;
    case PA_ERR_BUSY: return CaptureError::DeviceBusy;
    case PA_ERR_NOENTITY:
    case PA_ERR_CONNECTIONREFUSED:
    case PA_ERR_INVALIDSERVER:
    case PA_ERR_KILLED:
    case PA_ERR_CONNECTIONTERMINATED: return CaptureError::NoDevice;
    default: return CaptureError::Failed;
    }
}

} // namespace

struct Capture::Device {
    pa_simple* stream = nullptr;

    ~Device() { close(); }
    bool open(Source source, int* err) {
        close();
        const pa_sample_spec spec{PA_SAMPLE_FLOAT32LE, kSampleRate, 1};
        pa_buffer_attr attr{};
        attr.maxlength = static_cast<uint32_t>(-1);
        attr.tlength = attr.prebuf = attr.minreq = static_cast<uint32_t>(-1);
        attr.fragsize = kReadFrames * sizeof(float);
        stream = pa_simple_new(nullptr, "ShadeTube", PA_STREAM_RECORD, source == Source::System ? "@DEFAULT_MONITOR@" : nullptr,
                               source == Source::System ? "Song recognition (system sound)" : "Song recognition (microphone)", &spec,
                               nullptr, &attr, err);
        return stream != nullptr;
    }
    void close() {
        if (stream) pa_simple_free(stream);
        stream = nullptr;
    }
};

bool Capture::outputHeldExclusively() { return false; }   // no exclusive output on PulseAudio / PipeWire

bool Capture::start(Source source) {
    stop();
    source_ = source;
    error_ = CaptureError::None;
    level_ = 0;
    reopened_ = 0;
    {
        std::lock_guard lock(mutex_);
        out_.clear();
    }
    newConversion();
    auto d = std::make_shared<Device>();
    int err = 0;
    if (!d->open(source, &err)) {
        ST_LOG_WARN(kTag, "the {} can't be captured ({})", sourceName(source), pa_strerror(err));
        error_ = errorOf(err);
        return false;
    }
    ownIncluded_ = source == Source::System;
    thread_ = std::jthread([this, d](std::stop_token st) {
        audio::plat::setThreadName("st-capture");
        run(st, d);
    });
    return true;
}

void Capture::stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();   // the loop sees it after the read in progress (20 ms at most)
    thread_.join();
    level_ = 0;
}

void Capture::run(std::stop_token st, std::shared_ptr<Device> d) {
    std::vector<float> buffer(kReadFrames);
    auto lastOk = std::chrono::steady_clock::now();
    bool lost = false;
    while (!st.stop_requested()) {
        int err = 0;
        if (!lost) {
            if (pa_simple_read(d->stream, buffer.data(), buffer.size() * sizeof(float), &err) == 0) {
                deliver(buffer.data(), kReadFrames, 1, kSampleRate, false);
                lastOk = std::chrono::steady_clock::now();
                continue;
            }
            ST_LOG_INFO(kTag, "the capture stopped ({}): reopening on the current default device", pa_strerror(err));
            d->close();
            lost = true;
        }
        // Ours went away (or the server restarted): the current default, retried for a while.
        if (d->open(source_, &err)) {
            ++reopened_;
            lost = false;
            lastOk = std::chrono::steady_clock::now();
            newDeviceFormat();
            ST_LOG_INFO(kTag, "capture reopened on the current default device");
            continue;
        }
        if (std::chrono::steady_clock::now() - lastOk > std::chrono::seconds(4)) {
            ST_LOG_WARN(kTag, "no {} to capture any more ({})", sourceName(source_), pa_strerror(err));
            error_ = errorOf(err) == CaptureError::Failed ? CaptureError::NoDevice : errorOf(err);
            break;
        }
        for (int i = 0; i < 25 && !st.stop_requested(); ++i) audio::plat::sleepMs(10);
    }
    d->close();
}

} // namespace st::recognize
