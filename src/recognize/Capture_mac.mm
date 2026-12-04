// Song recognition capture on macOS (see Capture.h).
//
// Microphone: the default input through miniaudio's Core Audio backend, asked for 16 kHz mono float (Core Audio
// converts), so the samples go straight to deliver() from the device's callback. miniaudio follows a new default input
// by itself; a device that stops (unplugged, its format reset) is reopened on the current default, retried for 4 s as
// on Linux. Access: macOS asks once (the app's NSMicrophoneUsageDescription); start() waits for that answer, and a
// denied microphone is AccessDenied - Core Audio would otherwise deliver silence.
//
// System sound: not yet (a Core Audio process tap, macOS 14.4+): start() reports NoDevice.
#include "recognize/Capture.h"

#include "audio/Platform.h"
#include "core/Log.h"
#include "recognize/Signature.h"

#include <miniaudio.h>

#import <AVFoundation/AVFoundation.h>

#include <chrono>

namespace st::recognize {

namespace {

constexpr char kTag[] = "recognize";

// The microphone permission: asked when it was never answered (the prompt; up to a minute for the answer). A binary
// outside an app bundle has no usage description to ask with (macOS would end the process): the terminal that started
// it holds the permission then, and the device is just opened.
bool microphoneAllowed() {
    if (![NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"]) return true;
    switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
    case AVAuthorizationStatusAuthorized: return true;
    case AVAuthorizationStatusDenied:
    case AVAuthorizationStatusRestricted: return false;
    case AVAuthorizationStatusNotDetermined: break;
    }
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block BOOL granted = NO;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                             completionHandler:^(BOOL ok) {
                                 granted = ok;
                                 dispatch_semaphore_signal(answered);
                             }];
    dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC));
    return granted;
}

} // namespace

struct Capture::Device {
    Capture* owner = nullptr;
    ma_device device{};
    bool open = false;
    std::atomic<bool> stopped{false};   // Core Audio stopped it (the device went away)

    ~Device() { close(); }

    ma_result start() {
        close();
        stopped = false;
        ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
        cfg.capture.format = ma_format_f32;
        cfg.capture.channels = 1;
        cfg.sampleRate = kSampleRate;
        cfg.periodSizeInMilliseconds = 20;
        cfg.pUserData = this;
        cfg.dataCallback = [](ma_device* d, void*, const void* in, ma_uint32 frames) {
            auto* self = static_cast<Device*>(d->pUserData);
            if (in && frames) self->owner->deliver(static_cast<const float*>(in), frames, 1, kSampleRate, false);
        };
        cfg.notificationCallback = [](const ma_device_notification* n) {
            if (n->type == ma_device_notification_type_stopped)
                static_cast<Device*>(n->pDevice->pUserData)->stopped = true;
        };
        ma_result r = ma_device_init(nullptr, &cfg, &device);
        if (r != MA_SUCCESS) return r;
        open = true;
        r = ma_device_start(&device);
        if (r != MA_SUCCESS) close();
        return r;
    }
    void close() {
        if (open) ma_device_uninit(&device);   // waits for a callback in progress
        open = false;
    }
};

bool Capture::outputHeldExclusively() { return false; }   // Core Audio's hog mode isn't something we can capture around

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
    if (source == Source::System) {
        ST_LOG_WARN(kTag, "capturing the system sound is not available on macOS yet");
        error_ = CaptureError::NoDevice;
        return false;
    }
    if (!microphoneAllowed()) {
        ST_LOG_WARN(kTag, "the microphone is not allowed (System Settings › Privacy & Security › Microphone)");
        error_ = CaptureError::AccessDenied;
        return false;
    }
    auto d = std::make_shared<Device>();
    d->owner = this;
    if (const ma_result r = d->start(); r != MA_SUCCESS) {
        ST_LOG_WARN(kTag, "the microphone can't be captured ({})", ma_result_description(r));
        error_ = r == MA_NO_DEVICE || r == MA_DEVICE_TYPE_NOT_SUPPORTED ? CaptureError::NoDevice : CaptureError::Failed;
        return false;
    }
    ownIncluded_ = false;
    thread_ = std::jthread([this, d](std::stop_token st) {
        audio::plat::setThreadName("st-capture");
        run(st, d);
    });
    return true;
}

void Capture::stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();   // the loop looks every 20 ms
    thread_.join();
    level_ = 0;
}

// The samples come in on Core Audio's thread (the device's callback); this thread only watches for the device stopping.
void Capture::run(std::stop_token st, std::shared_ptr<Device> d) {
    auto lastOk = std::chrono::steady_clock::now();
    while (!st.stop_requested()) {
        if (!d->stopped) {
            lastOk = std::chrono::steady_clock::now();
            audio::plat::sleepMs(20);
            continue;
        }
        d->close();          // no callback runs from here on
        newDeviceFormat();
        ma_result r = d->start();   // the current default input
        if (r == MA_SUCCESS) {
            ++reopened_;
            ST_LOG_INFO(kTag, "capture reopened on the current default microphone");
            continue;
        }
        if (std::chrono::steady_clock::now() - lastOk > std::chrono::seconds(4)) {
            ST_LOG_WARN(kTag, "no microphone to capture any more ({})", ma_result_description(r));
            error_ = CaptureError::NoDevice;
            break;
        }
        for (int i = 0; i < 25 && !st.stop_requested(); ++i) audio::plat::sleepMs(10);
    }
    d->close();
}

} // namespace st::recognize
