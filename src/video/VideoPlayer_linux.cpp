// VideoPlayer on Linux: the decoder (FFmpeg, BGRA slots), the scheduler, and the frame on screen as a BGRA picture in
// memory for the window side to draw (see VideoPlayer.h). The scheduling is the Windows player's, step for step.
#include "video/VideoPlayer.h"

#include "core/Log.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <cstring>

namespace st::video {

VideoPlayer::VideoPlayer(Source source, int64_t startUs, bool /*software: always*/) {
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
    // Only the UI takes frames off the queue, so the peeked indices hold until here; the catch-up comes after (it may
    // drop more of them).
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

// The slot goes back to the decoder right after (take), so its pixels are copied into the picture once, when the frame
// on screen changes.
void VideoPlayer::convert(const VideoDecoder::Frame& f) {
    const auto& slot = decoder_->slot(f.slot);
    const int w = format_.texWidth, h = format_.texHeight;
    const size_t bytes = static_cast<size_t>(w) * 4 * static_cast<size_t>(std::max(0, h));
    if (w <= 0 || h <= 0 || slot.pixels.size() != bytes) return;   // a size change on its way: the next frame has it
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
        d.vp9 = avcodec_find_decoder(AV_CODEC_ID_VP9) != nullptr;
        // FFmpeg's own "av1" decoder only drives hardware accelerators: software AV1 is libdav1d or libaom.
        d.av1 = avcodec_find_decoder_by_name("libdav1d") != nullptr || avcodec_find_decoder_by_name("libaom-av1") != nullptr;
        ST_LOG_INFO("video", "optional decoders: VP9 {}, AV1 {}", d.vp9 ? "yes" : "no", d.av1 ? "yes" : "no");
        return d;
    }();
    return cached;
}

} // namespace st::video
