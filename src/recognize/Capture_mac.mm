// Song recognition capture on macOS (see Capture.h).
//
// Microphone: the default input through miniaudio's Core Audio backend, asked for 16 kHz mono float (Core Audio
// converts), so the samples go straight to deliver() from the device's callback. miniaudio follows a new default input
// by itself; a device that stops (unplugged, its format reset) is reopened on the current default, retried for 4 s as
// on Linux. Access: macOS asks once (the app's NSMicrophoneUsageDescription); start() waits for that answer, and a
// denied microphone is AccessDenied - Core Audio would otherwise deliver silence.
//
// System sound (macOS 14.2+): a Core Audio process tap of everything played except ShadeTube's own process (so the app
// never recognizes its own playback, as Windows' process loopback), read through a private aggregate device whose IO
// block delivers the tap's float samples at the device's rate. The first capture asks for "System Audio Recording"
// (the bundle's NSAudioCaptureUsageDescription); without that permission Core Audio delivers silence. On an older
// macOS start() reports NoDevice.
#include "recognize/Capture.h"

#include "audio/Platform.h"
#include "core/Log.h"
#include "recognize/Signature.h"

#include <miniaudio.h>

#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>

#include <chrono>
#include <functional>
#include <memory>
#include <vector>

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

AudioObjectPropertyAddress global(AudioObjectPropertySelector selector,
                                  AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return {selector, scope, kAudioObjectPropertyElementMain};
}

// ShadeTube's own process object (Core Audio has one once the process has opened audio); unknown otherwise.
AudioObjectID ownProcessObject() {
    pid_t pid = getpid();
    AudioObjectID object = kAudioObjectUnknown;
    UInt32 size = sizeof object;
    const AudioObjectPropertyAddress a = global(kAudioHardwarePropertyTranslatePIDToProcessObject);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof pid, &pid, &size, &object);
    return object;
}

NSString* defaultOutputUid() {
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof device;
    const AudioObjectPropertyAddress a = global(kAudioHardwarePropertyDefaultOutputDevice);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, &device) != noErr) return nil;
    CFStringRef uid = nullptr;
    size = sizeof uid;
    const AudioObjectPropertyAddress u = global(kAudioDevicePropertyDeviceUID);
    if (AudioObjectGetPropertyData(device, &u, 0, nullptr, &size, &uid) != noErr || !uid) return nil;
    return (__bridge_transfer NSString*)uid;
}

// The system sound: the tap, the private aggregate device that reads it and its IO block.
struct SystemTap {
    std::function<void(const float*, uint32_t frames, uint32_t channels, uint32_t rate)> sink;
    AudioObjectID tap = kAudioObjectUnknown, aggregate = kAudioObjectUnknown;
    AudioDeviceIOProcID proc = nullptr;
    dispatch_queue_t queue = nil;
    uint32_t rate = 0;
    std::vector<float> interleaved;   // IO queue: a non-interleaved buffer list put together
    bool ownExcluded = false;

    ~SystemTap() { close(); }

    OSStatus open() API_AVAILABLE(macos(14.2)) {
        const AudioObjectID own = ownProcessObject();
        ownExcluded = own != kAudioObjectUnknown;
        CATapDescription* desc =
            [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:ownExcluded ? @[ @(own) ] : @[]];
        desc.UUID = [NSUUID UUID];
        desc.name = @"ShadeTube song recognition";
        desc.privateTap = YES;
        desc.muteBehavior = CATapUnmuted;
        if (OSStatus s = AudioHardwareCreateProcessTap(desc, &tap); s != noErr) return s;
        NSString* output = defaultOutputUid();
        if (!output) return kAudioHardwareBadDeviceError;
        NSDictionary* config = @{
            @kAudioAggregateDeviceNameKey : @"ShadeTube song recognition",
            @kAudioAggregateDeviceUIDKey : [NSUUID UUID].UUIDString,
            @kAudioAggregateDeviceMainSubDeviceKey : output,
            @kAudioAggregateDeviceIsPrivateKey : @YES,
            @kAudioAggregateDeviceIsStackedKey : @NO,
            @kAudioAggregateDeviceTapAutoStartKey : @YES,
            @kAudioAggregateDeviceSubDeviceListKey : @[ @{@kAudioSubDeviceUIDKey : output} ],
            @kAudioAggregateDeviceTapListKey :
                @[ @{@kAudioSubTapDriftCompensationKey : @YES, @kAudioSubTapUIDKey : desc.UUID.UUIDString} ],
        };
        if (OSStatus s = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)config, &aggregate); s != noErr)
            return s;
        Float64 nominal = 0;
        UInt32 size = sizeof nominal;
        const AudioObjectPropertyAddress r = global(kAudioDevicePropertyNominalSampleRate);
        if (AudioObjectGetPropertyData(aggregate, &r, 0, nullptr, &size, &nominal) != noErr || nominal <= 0)
            return kAudioHardwareUnspecifiedError;
        rate = static_cast<uint32_t>(nominal);
        queue = dispatch_queue_create("st-capture-tap", DISPATCH_QUEUE_SERIAL);
        SystemTap* self = this;
        OSStatus s = AudioDeviceCreateIOProcIDWithBlock(
            &proc, aggregate, queue,
            ^(const AudioTimeStamp*, const AudioBufferList* in, const AudioTimeStamp*, AudioBufferList*, const AudioTimeStamp*) {
                self->onInput(in);
            });
        if (s != noErr) return s;
        return AudioDeviceStart(aggregate, proc);
    }

    void onInput(const AudioBufferList* in) {
        if (!in || in->mNumberBuffers == 0 || !sink) return;
        const AudioBuffer& first = in->mBuffers[0];
        if (!first.mData || first.mNumberChannels == 0) return;
        if (in->mNumberBuffers == 1) {   // interleaved
            const uint32_t channels = first.mNumberChannels;
            sink(static_cast<const float*>(first.mData), first.mDataByteSize / (sizeof(float) * channels), channels, rate);
            return;
        }
        // One buffer per channel: interleaved for deliver().
        const uint32_t channels = in->mNumberBuffers;
        const uint32_t frames = first.mDataByteSize / sizeof(float);
        interleaved.resize(static_cast<size_t>(frames) * channels);
        for (uint32_t c = 0; c < channels; ++c) {
            const auto* src = static_cast<const float*>(in->mBuffers[c].mData);
            for (uint32_t i = 0; i < frames; ++i) interleaved[static_cast<size_t>(i) * channels + c] = src ? src[i] : 0.f;
        }
        sink(interleaved.data(), frames, channels, rate);
    }

    void close() {
        if (aggregate != kAudioObjectUnknown && proc) {
            AudioDeviceStop(aggregate, proc);
            AudioDeviceDestroyIOProcID(aggregate, proc);   // waits for the IO block in progress
        }
        proc = nullptr;
        if (aggregate != kAudioObjectUnknown) AudioHardwareDestroyAggregateDevice(aggregate);
        aggregate = kAudioObjectUnknown;
        if (tap != kAudioObjectUnknown) {
            if (@available(macOS 14.2, *)) AudioHardwareDestroyProcessTap(tap);
        }
        tap = kAudioObjectUnknown;
    }
};

} // namespace

struct Capture::Device {
    Capture* owner = nullptr;
    ma_device device{};
    bool open = false;
    std::atomic<bool> stopped{false};   // Core Audio stopped it (the device went away)
    std::unique_ptr<SystemTap> system;   // the system sound instead of the microphone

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
        system.reset();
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
    if (source == Source::System) return startSystem();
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

bool Capture::startSystem() {
    if (@available(macOS 14.2, *)) {
        auto d = std::make_shared<Device>();
        d->owner = this;
        d->system = std::make_unique<SystemTap>();
        d->system->sink = [this](const float* in, uint32_t frames, uint32_t channels, uint32_t rate) {
            deliver(in, frames, channels, rate, false);
        };
        if (const OSStatus s = d->system->open(); s != noErr) {
            ST_LOG_WARN(kTag, "the system sound can't be captured (Core Audio {})", static_cast<int>(s));
            error_ = CaptureError::Failed;
            return false;
        }
        ownIncluded_ = !d->system->ownExcluded;
        ST_LOG_INFO(kTag, "system sound: a process tap at {} Hz{}", d->system->rate,
                    d->system->ownExcluded ? ", ShadeTube's own sound left out" : "");
        thread_ = std::jthread([this, d](std::stop_token st) {
            audio::plat::setThreadName("st-capture");
            run(st, d);
        });
        return true;
    }
    ST_LOG_WARN(kTag, "capturing the system sound needs macOS 14.2");
    error_ = CaptureError::NoDevice;
    return false;
}

void Capture::stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();   // the loop looks every 20 ms
    thread_.join();
    level_ = 0;
}

// The samples come in on Core Audio's thread (the device's callback); this thread only watches for the device stopping.
void Capture::run(std::stop_token st, std::shared_ptr<Device> d) {
    if (d->system) {   // the tap follows every output itself: nothing to reopen
        while (!st.stop_requested()) audio::plat::sleepMs(20);
        d->close();
        return;
    }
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
