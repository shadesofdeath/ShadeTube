#pragma once
// FFmpeg's AVIOContext over a ProgressiveBuffer (Linux; internal to st_audio / st_video) — what audio/MfByteStream is to
// Media Foundation on Windows.
//
// - Reads block on the buffer until the bytes are downloaded (a read far ahead of the download moves it there).
// - Seeks are free (random access); AVSEEK_SIZE answers the buffer's length (it must already be known).
// - A ByteStreamView replaces the start of the stream (a fragmented MP4 with its edit list freed, video mode's seeks).
// - A read that the buffer interrupts (Track::seek -> interruptWaiters) fails with AVERROR_EXIT and sets
//   interrupted(); a failed / cancelled buffer fails it with AVERROR(EIO) and sets failed(). The caller maps them to
//   E_ABORT / MF_E_NET_READ, as the Media Foundation path does.
//
// Not thread-safe: one decoder thread.
#include "audio/ByteStreamView.h"

#include <cstdint>
#include <memory>

struct AVIOContext;

namespace st::audio {

class ProgressiveBuffer;

class FfmpegIo {
public:
    FfmpegIo(std::shared_ptr<ProgressiveBuffer> buffer, std::shared_ptr<const ByteStreamView> view = nullptr);
    ~FfmpegIo();
    FfmpegIo(const FfmpegIo&) = delete;
    FfmpegIo& operator=(const FfmpegIo&) = delete;

    AVIOContext* context() const { return io_; }   // null if it could not be allocated
    bool interrupted() const { return interrupted_; }
    bool failed() const { return failed_; }
    void clearInterrupted() { interrupted_ = false; }

private:
    static int readPacket(void* opaque, uint8_t* buf, int size);
    static int64_t seek(void* opaque, int64_t offset, int whence);

    std::shared_ptr<ProgressiveBuffer> buffer_;
    std::shared_ptr<const ByteStreamView> view_;
    int64_t length_ = 0;   // of the stream as FFmpeg sees it (the view's head + the buffer after bodyOffset)
    int64_t pos_ = 0;
    bool interrupted_ = false, failed_ = false;
    AVIOContext* io_ = nullptr;
};

} // namespace st::audio
