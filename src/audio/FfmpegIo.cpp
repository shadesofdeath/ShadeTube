#include "audio/FfmpegIo.h"

#include "audio/ProgressiveBuffer.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

namespace st::audio {

namespace {
constexpr int kIoBuffer = 64 * 1024;   // FFmpeg's read granularity (the buffer publishes 64 KB pieces too)
} // namespace

FfmpegIo::FfmpegIo(std::shared_ptr<ProgressiveBuffer> buffer, std::shared_ptr<const ByteStreamView> view)
    : buffer_(std::move(buffer)), view_(std::move(view)) {
    const int64_t total = buffer_ ? buffer_->length() : 0;
    length_ = view_ ? static_cast<int64_t>(view_->head.size()) + std::max<int64_t>(0, total - view_->bodyOffset) : total;
    auto* mem = static_cast<unsigned char*>(av_malloc(kIoBuffer));
    if (!mem) return;
    io_ = avio_alloc_context(mem, kIoBuffer, 0, this, &FfmpegIo::readPacket, nullptr, &FfmpegIo::seek);
    if (!io_) av_free(mem);
}

FfmpegIo::~FfmpegIo() {
    if (io_) {
        av_freep(&io_->buffer);
        avio_context_free(&io_);
    }
}

int FfmpegIo::readPacket(void* opaque, uint8_t* buf, int size) {
    auto* self = static_cast<FfmpegIo*>(opaque);
    if (size <= 0) return 0;
    const int64_t left = self->length_ - self->pos_;
    if (left <= 0) return AVERROR_EOF;
    size_t n = static_cast<size_t>(std::min<int64_t>(size, left));
    int64_t pos = self->pos_;
    size_t done = 0;
    if (self->view_) {
        const auto& head = self->view_->head;
        if (pos < static_cast<int64_t>(head.size())) {
            const size_t k = std::min(n, head.size() - static_cast<size_t>(pos));
            std::memcpy(buf, head.data() + pos, k);
            done = k;
            pos += static_cast<int64_t>(k);
        }
    }
    if (done < n) {
        const int64_t offset = self->view_ ? self->view_->bodyOffset + (pos - static_cast<int64_t>(self->view_->head.size())) : pos;
        switch (self->buffer_->read(offset, buf + done, n - done)) {
        case ProgressiveBuffer::ReadStatus::Ok: break;
        case ProgressiveBuffer::ReadStatus::Interrupted:
            self->interrupted_ = true;
            return AVERROR_EXIT;
        default:
            self->failed_ = true;
            return AVERROR(EIO);
        }
    }
    self->pos_ += static_cast<int64_t>(n);
    return static_cast<int>(n);
}

int64_t FfmpegIo::seek(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<FfmpegIo*>(opaque);
    if (whence & AVSEEK_SIZE) return self->length_;
    int64_t to = 0;
    switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET: to = offset; break;
    case SEEK_CUR: to = self->pos_ + offset; break;
    case SEEK_END: to = self->length_ + offset; break;
    default: return AVERROR(EINVAL);
    }
    if (to < 0) return AVERROR(EINVAL);
    self->pos_ = to;
    return to;
}

} // namespace st::audio
