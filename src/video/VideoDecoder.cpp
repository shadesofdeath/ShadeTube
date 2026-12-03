// VideoDecoder's platform-neutral half: the frame queue, the slots, seeks and skips (see VideoDecoder.h). The decode
// thread (run / open / decodeOne) is VideoDecoder_win.cpp (Media Foundation) or VideoDecoder_linux.cpp (FFmpeg).
#include "video/VideoDecoder.h"

#include "audio/Platform.h"
#include "audio/ProgressiveBuffer.h"
#include "core/Log.h"

#ifdef _WIN32
#include <d2d1_1.h>   // ID2D1Multithread: releaseSlots() lets the Direct2D lock go
#endif

#include <algorithm>

namespace st::video {

void VideoDecoder::start(int64_t startUs) {
    for (int i = kSlots - 1; i >= 0; --i) free_.push_back(i);
    seekTo_ = std::max<int64_t>(0, startUs);
    seekRequestedAt_ = audio::plat::tickMs();   // the first frame's latency includes opening the stream
    seekGen_ = 1;
    thread_ = std::thread([this] { run(); });
}

void VideoDecoder::stop() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
        if (buffer_) buffer_->cancel();   // a read blocked on the network fails at once
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard lock(mutex_);
    ready_.clear();
    releaseSlots();
}

void VideoDecoder::releaseSlots() {
    for (auto& s : slots_) {
#ifdef _WIN32
        s.texture.Reset();
#endif
        s.pixels = {};
    }
    slotBytes_ = 0;
#ifdef _WIN32
    device_.Reset();
    d2dLock_.Reset();
#endif
}

void VideoDecoder::seek(int64_t us) {
    {
        std::lock_guard lock(mutex_);
        seekTo_ = std::max<int64_t>(0, us);
        seekRequestedAt_ = audio::plat::tickMs();
        ++seekGen_;
        flushQueueLocked();
    }
    cv_.notify_all();
}

void VideoDecoder::skipUntil(int64_t us) {
    {
        std::lock_guard lock(mutex_);
        if (us <= discardUntilUs_) return;
        discardUntilUs_ = us;
        size_t keep = 0;
        while (keep < ready_.size() && ready_[keep].ptsUs + ready_[keep].durUs <= us) ++keep;
        for (size_t i = 0; i < keep; ++i) free_.push_back(ready_[i].slot);
        ready_.erase(ready_.begin(), ready_.begin() + static_cast<ptrdiff_t>(keep));
    }
    cv_.notify_all();
}

void VideoDecoder::flushQueueLocked() {
    for (const auto& f : ready_) free_.push_back(f.slot);
    ready_.clear();
}

std::string VideoDecoder::error() const {
    std::lock_guard lock(mutex_);
    return error_;
}

VideoFormat VideoDecoder::format() const {
    std::lock_guard lock(mutex_);
    return format_;
}

void VideoDecoder::peek(std::vector<Frame>& out) const {
    std::lock_guard lock(mutex_);
    out = ready_;
}

void VideoDecoder::take(int count) {
    {
        std::lock_guard lock(mutex_);
        count = std::min<int>(count, static_cast<int>(ready_.size()));
        for (int i = 0; i < count; ++i) free_.push_back(ready_[static_cast<size_t>(i)].slot);
        ready_.erase(ready_.begin(), ready_.begin() + count);
    }
    if (count > 0) cv_.notify_all();
}

float VideoDecoder::bufferedFraction() const {
    std::lock_guard lock(mutex_);
    return buffer_ ? buffer_->fraction() : 0.f;
}

size_t VideoDecoder::bufferedBytes() const { return slotBytes_.load(); }

void VideoDecoder::fail(std::string message) {
    ST_LOG_WARN("video", "decoder: {}", message);
    {
        std::lock_guard lock(mutex_);
        error_ = std::move(message);
    }
    if (buffer_ && buffer_->expired()) expired_ = true;
    state_.store(DecoderState::Failed, std::memory_order_release);
}

} // namespace st::video
