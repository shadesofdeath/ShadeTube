// VideoPlayer on macOS: the VideoDecoder (VideoToolbox hardware decode into BGRA slots), the SyncScheduler, and the
// frame on screen as a BGRA VideoPlayer::Picture in memory. Matches VideoPlayer_linux.cpp step for step.
#include "video/VideoPlayer.h"

#include "core/Log.h"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cstring>

namespace st::video {

namespace {

bool probeCodec(CMVideoCodecType codec, const uint8_t* atomData, size_t atomSize, CFStringRef atomKey) {
    VTRegisterSupplementalVideoDecoderIfAvailable(codec);
    if (VTIsHardwareDecodeSupported(codec)) return true;

    CFMutableDictionaryRef ext = CFDictionaryCreateMutable(kCFAllocatorDefault, 2,
                                                           &kCFTypeDictionaryKeyCallBacks,
                                                           &kCFTypeDictionaryValueCallBacks);
    if (!ext) return false;
    if (atomKey && atomData && atomSize > 0) {
        CFDataRef data = CFDataCreate(kCFAllocatorDefault, atomData, static_cast<CFIndex>(atomSize));
        CFMutableDictionaryRef atoms = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                                 &kCFTypeDictionaryKeyCallBacks,
                                                                 &kCFTypeDictionaryValueCallBacks);
        if (data && atoms) {
            CFDictionarySetValue(atoms, atomKey, data);
            CFDictionarySetValue(ext, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
        }
        if (data) CFRelease(data);
        if (atoms) CFRelease(atoms);
    }

    CMVideoFormatDescriptionRef desc = nullptr;
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, 1280, 720, ext, &desc);
    CFRelease(ext);
    if (st != noErr || !desc) {
        if (desc) CFRelease(desc);
        return false;
    }

    CFMutableDictionaryRef dstAttrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                                &kCFTypeDictionaryKeyCallBacks,
                                                                &kCFTypeDictionaryValueCallBacks);
    SInt32 bgra = kCVPixelFormatType_32BGRA;
    CFNumberRef fmtNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bgra);
    if (dstAttrs && fmtNum) {
        CFDictionarySetValue(dstAttrs, kCVPixelBufferPixelFormatTypeKey, fmtNum);
    }
    if (fmtNum) CFRelease(fmtNum);

    VTDecompressionOutputCallbackRecord cb{};
    VTDecompressionSessionRef session = nullptr;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, desc, nullptr, dstAttrs, &cb, &session);
    if (dstAttrs) CFRelease(dstAttrs);
    CFRelease(desc);
    if (st == noErr && session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
        return true;
    }
    return false;
}

}   // namespace

VideoPlayer::VideoPlayer(Source source, int64_t startUs, bool /*software*/) {
    decoder_ = std::make_unique<VideoDecoder>(std::move(source), startUs);
    sched_.restart(startUs);
}

VideoPlayer::~VideoPlayer() { releaseAll(); }

void VideoPlayer::releaseAll() {
    decoder_.reset();   // joins the decoder thread: its demuxer, decoder and slots go first
    display_ = {};
    picture_ = {};
}

DecoderState VideoPlayer::state() const { return decoder_ ? decoder_->state() : DecoderState::Failed; }

size_t VideoPlayer::gpuBytes() const { return (decoder_ ? decoder_->bufferedBytes() : 0) + display_.size(); }

double VideoPlayer::nextFrameInMs(int64_t clockUs, double rate) const {
    if (!decoder_ || lost_) return 1e9;
    if (sched_.waitingForFirst() || queue_.empty()) return state() == DecoderState::Ended && !sched_.waitingForFirst() ? 1e9 : 30;
    if (rate <= 0) return 1e9;
    const double ms = static_cast<double>(queue_.front().ptsUs - clockUs) / 1000.0 / rate;
    return std::clamp(ms, 1.0, 250.0);
}

const VideoPlayer::Picture* VideoPlayer::frame(int64_t clockUs, double rate, double nowMs) {
    if (!decoder_) return nullptr;
    const Picture* shown = picture_.pixels ? &picture_ : nullptr;
    const DecoderState st = decoder_->state();
    if (st == DecoderState::Opening || st == DecoderState::Failed) return shown;
    decoder_->peek(queue_);
    times_.resize(queue_.size());
    for (size_t i = 0; i < queue_.size(); ++i) times_[i] = {queue_[i].ptsUs, queue_[i].durUs};
    sched_.setSeekLatency(decoder_->lastSeekLatencyMs());
    const auto p = sched_.pick(times_, clockUs, rate, nowMs, st == DecoderState::Ended);
    if (p.resync) {
        ST_LOG_DEBUG("video", "resync: clock {} ms, decoder at {} ms", clockUs / 1000,
                     queue_.empty() ? sched_.shownPts() / 1000 : queue_.front().ptsUs / 1000);
        decoder_->seek(p.resyncUs);
        queue_.clear();
        return shown;
    }
    if (p.show >= 0) {
        format_ = decoder_->format();
        convert(queue_[static_cast<size_t>(p.show)]);
    }
    if (p.consume > 0) {
        decoder_->take(p.consume);
        queue_.erase(queue_.begin(), queue_.begin() + std::min<size_t>(queue_.size(), static_cast<size_t>(p.consume)));
    }
    if (p.catchUpUs >= 0) {
        decoder_->skipUntil(p.catchUpUs);
        std::erase_if(queue_, [&](const VideoDecoder::Frame& f) { return f.ptsUs + f.durUs <= p.catchUpUs; });
    }
    return picture_.pixels ? &picture_ : nullptr;
}

void VideoPlayer::convert(const VideoDecoder::Frame& f) {
    const auto& slot = decoder_->slot(f.slot);
    const int w = format_.texWidth, h = format_.texHeight;
    const size_t bytes = static_cast<size_t>(w) * 4 * static_cast<size_t>(std::max(0, h));
    if (w <= 0 || h <= 0 || slot.pixels.size() != bytes) return;
    if (display_.size() != bytes) display_.assign(bytes, 0);
    std::memcpy(display_.data(), slot.pixels.data(), bytes);
    picture_.pixels = display_.data();
    picture_.width = w;
    picture_.height = h;
    picture_.stride = w * 4;
    ++picture_.serial;
}

OptionalDecoders optionalDecoders() {
    static const OptionalDecoders cached = [] {
        OptionalDecoders d;
        // Minimal vpcC (version 1, flags 0, profile 0, level 31, bitDepth 8, chroma 1, fullRange 0, ...)
        static const uint8_t kVpcC[12] = {1, 0, 0, 0, 0, 31, 0x82, 1, 1, 1, 0, 0};
        // Minimal av1C (marker=1 version=1, seq_profile=0 seq_level_idx_0=4, ...)
        static const uint8_t kAv1C[4] = {0x81, 0x04, 0x0C, 0x00};
        d.vp9 = probeCodec(kCMVideoCodecType_VP9, kVpcC, sizeof(kVpcC), CFSTR("vpcC"));
        d.av1 = probeCodec(kCMVideoCodecType_AV1, kAv1C, sizeof(kAv1C), CFSTR("av1C"));
        ST_LOG_INFO("video", "optional decoders (VideoToolbox): VP9 {}, AV1 {}",
                    d.vp9 ? "yes" : "no", d.av1 ? "yes" : "no");
        return d;
    }();
    return cached;
}

}   // namespace st::video
