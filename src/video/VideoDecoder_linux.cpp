// VideoDecoder's decode thread on Linux: the download (audio/ProgressiveBuffer) through audio/FfmpegIo into libavformat,
// libavcodec's software decoders, libswscale to BGRA in the slots (see VideoDecoder.h). The queue, the slots and the seek
// rules are VideoDecoder.cpp, shared with the Media Foundation path.
#include "video/VideoDecoder.h"

#include "audio/FfmpegIo.h"
#include "audio/Platform.h"
#include "audio/ProgressiveBuffer.h"
#include "core/Log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <format>
#include <thread>

namespace st::video {

namespace {

constexpr int kMaxBadPackets = 50;   // corrupt packets in a row before the stream counts as broken
constexpr AVRational kMicros{1, 1'000'000};

std::string avError(int err) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, text, sizeof text);
    return text;
}

// libswscale's YUV -> RGB matrix for the stream's colour space; unknown: BT.709 from 720 rows up, else BT.601 (as the
// Windows path guesses).
int matrixOf(AVColorSpace space, int height) {
    switch (space) {
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
    case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
    case AVCOL_SPC_FCC: return SWS_CS_FCC;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
    default: return height >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    }
}

bool fullRangeOf(AVColorRange range, int pixelFormat) {
    if (range == AVCOL_RANGE_JPEG) return true;
    switch (pixelFormat) {   // the deprecated "J" formats carry full range in the format itself
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_YUVJ440P: return true;
    default: return false;
    }
}

// The software decoder for the stream: AV1 through libdav1d (else libaom); FFmpeg's own "av1" decoder only drives
// hardware accelerators.
const AVCodec* decoderFor(AVCodecID id) {
    if (id == AV_CODEC_ID_AV1) {
        for (const char* name : {"libdav1d", "libaom-av1"})
            if (const AVCodec* c = avcodec_find_decoder_by_name(name)) return c;
        return nullptr;
    }
    return avcodec_find_decoder(id);
}

} // namespace

struct VideoDecoder::Ff {
    std::unique_ptr<audio::FfmpegIo> io;
    AVFormatContext* fmt = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    int stream = -1;
    AVRational timeBase{1, 1};
    int64_t editUs = 0;          // a fragmented MP4's freed edit list: subtracted from the decoded times (as on Windows)
    bool draining = false;       // the demuxer ended: the decoder got its flush packet
    bool positioned = true;      // lastPtsUs_ is where decoding goes on (false after a seek, until its first frame)
    int badPackets = 0;
    // A seek's check (see seekTo): the target its first frame must not start after, the decode time of the first
    // packet read after it (the key frame libavformat chose), how often it went one key frame further back.
    int64_t checkUs = -1;
    int64_t firstDts = AV_NOPTS_VALUE;
    int retreats = 0;
    // The BGRA conversion, made again when the frames' size, format or colours change.
    SwsContext* sws = nullptr;
    int swsWidth = 0, swsHeight = 0, swsFormat = -1, swsMatrix = -1;
    bool swsFull = false;

    // av_seek_frame to the key frame at or before `ts` (the stream's time base), else the first one after it; the
    // decoder flushed. False when the demuxer could not seek at all.
    bool seek(int64_t ts) {
        int err = av_seek_frame(fmt, stream, ts, AVSEEK_FLAG_BACKWARD);
        if (err < 0) err = av_seek_frame(fmt, stream, ts, 0);   // before the first key frame
        if (err < 0) return false;
        avcodec_flush_buffers(codec);
        draining = false;
        positioned = false;
        badPackets = 0;
        firstDts = AV_NOPTS_VALUE;
        return true;
    }

    ~Ff() {
        sws_freeContext(sws);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        if (fmt) avformat_close_input(&fmt);   // custom I/O: the context stays with `io`, freed after this
    }
};

VideoDecoder::VideoDecoder(Source source, int64_t startUs) : source_(std::move(source)) { start(startUs); }

VideoDecoder::~VideoDecoder() { stop(); }   // here: Ff is complete

void VideoDecoder::run() {
    audio::plat::setThreadName("st-video-decode");
    if (open()) {
        state_.store(DecoderState::Running, std::memory_order_release);
        while (decodeOne()) {
        }
    }
    ff_.reset();   // the demuxer, the decoder and its frame threads
    if (buffer_) {
        buffer_->cancel();
        buffer_->release();
    }
}

bool VideoDecoder::open() {
    {
        std::lock_guard lock(mutex_);
        if (quit_) return false;
        buffer_ = std::make_shared<audio::ProgressiveBuffer>(source_.url, source_.localPath, source_.contentLength, nullptr);
        buffer_->setReadAhead(source_.readAheadBytes);
        buffer_->start();
    }
    const int64_t length = buffer_->waitForLength();
    if (length < 0) {
        fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
        return false;
    }
    ff_ = std::make_unique<Ff>();
    Ff& f = *ff_;
    // A fragmented MP4: its segment index (a seek just ahead decodes on instead of moving) and, when the track has an
    // edit list, the init boxes with it freed (the offset comes off the times below, as on Windows).
    std::shared_ptr<audio::ByteStreamView> view;
    if (source_.mimeType == "video/mp4") {
        std::vector<uint8_t> head(static_cast<size_t>(std::min<int64_t>(length, 64 * 1024)));
        if (!head.empty() && buffer_->read(0, head.data(), head.size()) == audio::ProgressiveBuffer::ReadStatus::Ok) {
            index_ = parseFmp4Index(head, length);
            if (index_.valid())
                ST_LOG_INFO("video", "fragmented MP4: {} segments of ~{:.1f} s, edit {} ms", index_.segments.size(),
                            index_.segments[0].durationUs / 1e6, index_.editUs / 1000);
            if (auto fix = audio::freeFragmentedEditList(head)) {
                view = std::make_shared<audio::ByteStreamView>();
                view->head = std::move(fix->init);
                view->bodyOffset = fix->bodyOffset;
                f.editUs = fix->editUs;
            }
        }
    }
    f.io = std::make_unique<audio::FfmpegIo>(buffer_, view);
    f.fmt = avformat_alloc_context();
    f.packet = av_packet_alloc();
    f.frame = av_frame_alloc();
    if (!f.io->context() || !f.fmt || !f.packet || !f.frame) {
        fail("out of memory");
        return false;
    }
    f.fmt->pb = f.io->context();
    f.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    int err = avformat_open_input(&f.fmt, nullptr, nullptr, nullptr);
    if (err < 0) {
        f.fmt = nullptr;   // freed by avformat_open_input
        fail(f.io->failed() && !buffer_->errorMessage().empty() ? buffer_->errorMessage()
                                                                 : "no demuxer for this stream (" + avError(err) + ")");
        return false;
    }
    // The frame rate of a stream that does not state it (a fragmented MP4's empty moov) comes from its first frames.
    f.fmt->max_analyze_duration = AV_TIME_BASE;
    err = avformat_find_stream_info(f.fmt, nullptr);
    if (err < 0 && f.io->failed()) {
        fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
        return false;
    }
    f.stream = av_find_best_stream(f.fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (f.stream < 0) {
        fail("no video stream");
        return false;
    }
    for (unsigned i = 0; i < f.fmt->nb_streams; ++i)
        if (static_cast<int>(i) != f.stream) f.fmt->streams[i]->discard = AVDISCARD_ALL;
    AVStream* st = f.fmt->streams[f.stream];
    f.timeBase = st->time_base;
    const AVCodec* codec = decoderFor(st->codecpar->codec_id);
    if (!codec) {
        fail(std::format("no decoder for this video ({})", avcodec_get_name(st->codecpar->codec_id)));
        return false;
    }
    f.codec = avcodec_alloc_context3(codec);
    if (!f.codec || avcodec_parameters_to_context(f.codec, st->codecpar) < 0) {
        fail("decoder setup failed");
        return false;
    }
    f.codec->pkt_timebase = st->time_base;
    f.codec->thread_count = static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
    f.codec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    err = avcodec_open2(f.codec, codec, nullptr);
    if (err < 0) {
        fail(std::format("the {} decoder failed to open ({})", codec->name, avError(err)));
        return false;
    }
    VideoFormat vf;
    vf.width = vf.texWidth = st->codecpar->width;
    vf.height = vf.texHeight = st->codecpar->height;
    const AVRational rate = av_guess_frame_rate(f.fmt, st, nullptr);
    vf.fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0;
    vf.bt709 = matrixOf(st->codecpar->color_space, vf.height) != SWS_CS_ITU601;
    vf.fullRange = fullRangeOf(st->codecpar->color_range, st->codecpar->format);
    vf.hardware = false;
    if (vf.width <= 0 || vf.height <= 0) {
        fail("video without a size");
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        format_ = vf;
    }
    ST_LOG_INFO("video", "decoding {}x{} at {:.2f} fps, software ({}, {} threads), {}{}{}", vf.width, vf.height, vf.fps, codec->name,
                f.codec->thread_count, vf.bt709 ? "BT.709" : "BT.601", vf.fullRange ? " full range" : "",
                f.editUs ? std::format(", edit {:.1f} ms freed", f.editUs / 1000.0) : std::string());
    lastPtsUs_ = 0;   // at the start of the stream (a start further on moves there in decodeOne)
    f.positioned = true;
    return true;
}

// libavformat picks the key frame by its decode time, so with B-frames it can choose one whose picture starts after
// `us` (an MP4's key frame decodes before the B-frames shown ahead of it): the first frame is checked in decodeOne,
// which then goes one key frame further back (before that key frame's decode time).
bool VideoDecoder::seekTo(int64_t us) {
    Ff& f = *ff_;
    const int64_t ts = av_rescale_q(us + f.editUs, kMicros, f.timeBase);   // the stream's own time (edit list freed)
    if (!f.seek(ts)) {
        if (f.io->failed()) {
            fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
            return false;
        }
        ST_LOG_WARN("video", "seek to {} ms failed", us / 1000);
        avcodec_flush_buffers(f.codec);   // decoding goes on from where it is (as on Windows)
        f.draining = false;
        f.positioned = false;
    }
    f.checkUs = us > 0 ? us : -1;
    f.retreats = 0;
    return true;
}

// One step of the decode loop: a pending seek, then a frame out of the decoder (into a free slot), or one packet into
// it. False = leave the loop.
bool VideoDecoder::decodeOne() {
    int64_t seekTarget = -1;
    uint32_t gen = 0;
    {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] {
            return quit_ || seekTo_ >= 0 || (!free_.empty() && state_.load() != DecoderState::Ended);
        });
        if (quit_) return false;
        if (seekTo_ >= 0) {
            seekTarget = seekTo_;
            seekTo_ = -1;
            flushQueueLocked();
            discardUntilUs_ = seekTarget;
            seekTarget_ = seekTarget;
            seekStartedAt_ = seekRequestedAt_ ? seekRequestedAt_ : audio::plat::tickMs();
        }
        gen = seekGen_;
    }
    Ff& f = *ff_;
    if (seekTarget >= 0) {
        // Decoding on from here is cheaper than a seek when the target is just ahead (less than 2 s on, or in the same
        // segment of a fragmented MP4); the frames before it are skipped unconverted.
        const bool ahead = f.positioned && !f.draining && state_.load() != DecoderState::Ended && seekTarget >= lastPtsUs_ &&
                           (seekTarget - lastPtsUs_ < 2'000'000 ||
                            (index_.valid() && index_.segmentAt(seekTarget) == index_.segmentAt(lastPtsUs_)));
        if (!ahead && !seekTo(seekTarget)) return false;
        state_.store(DecoderState::Running, std::memory_order_release);
    }

    int err = avcodec_receive_frame(f.codec, f.frame);
    if (err == 0) {
        int64_t ts = f.frame->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE) ts = f.frame->pts;
#if LIBAVUTIL_VERSION_MAJOR >= 58
        const int64_t d = f.frame->duration;
#else
        const int64_t d = f.frame->pkt_duration;
#endif
        const double fps = format().fps;
        const int64_t durUs = d > 0 ? av_rescale_q(d, f.timeBase, kMicros) : fps > 0 ? static_cast<int64_t>(1e6 / fps) : 33'333;
        const int64_t ptsUs = ts != AV_NOPTS_VALUE ? av_rescale_q(ts, f.timeBase, kMicros) - f.editUs : lastPtsUs_ + durUs;
        if (f.checkUs >= 0) {
            const int64_t target = f.checkUs;
            f.checkUs = -1;
            if (ptsUs > target + 1000 && f.firstDts != AV_NOPTS_VALUE && f.retreats < 3) {
                // The chosen key frame starts after the target: the one before it.
                av_frame_unref(f.frame);
                ++f.retreats;
                const int64_t before = f.firstDts - 1;
                if (f.seek(before) || f.seek(av_rescale_q(target + f.editUs, kMicros, f.timeBase))) f.checkUs = target;
                return true;
            }
        }
        lastPtsUs_ = ptsUs;
        f.positioned = true;
        const bool ok = deliver(ptsUs, durUs, gen);
        av_frame_unref(f.frame);
        return ok;
    }
    if (err == AVERROR_EOF) {
        state_.store(DecoderState::Ended, std::memory_order_release);
        ST_LOG_DEBUG("video", "end of the video stream");
        return true;
    }
    if (err != AVERROR(EAGAIN)) {   // a frame the decoder gave up on: the next ones may still come
        if (++f.badPackets > kMaxBadPackets) {
            fail("decoding failed (" + avError(err) + ")");
            return false;
        }
        return true;
    }
    if (f.draining) {   // flushed and nothing more: treat as the end
        state_.store(DecoderState::Ended, std::memory_order_release);
        return true;
    }
    err = av_read_frame(f.fmt, f.packet);
    {
        std::lock_guard lock(mutex_);
        if (quit_) {
            av_packet_unref(f.packet);
            return false;
        }
    }
    if (err < 0) {
        if (f.io->failed() || buffer_->failed()) {
            fail(buffer_->errorMessage().empty() ? "download failed (" + avError(err) + ")" : buffer_->errorMessage());
            return false;
        }
        if (err == AVERROR_EOF || avio_feof(f.fmt->pb)) {
            avcodec_send_packet(f.codec, nullptr);   // the frames still inside the decoder come out, then AVERROR_EOF
            f.draining = true;
            return true;
        }
        if (++f.badPackets > kMaxBadPackets) {
            fail("demuxing failed (" + avError(err) + ")");
            return false;
        }
        return true;
    }
    if (f.packet->stream_index == f.stream) {
        if (f.checkUs >= 0 && f.firstDts == AV_NOPTS_VALUE) f.firstDts = f.packet->dts != AV_NOPTS_VALUE ? f.packet->dts : f.packet->pts;
        err = avcodec_send_packet(f.codec, f.packet);
        if (err < 0 && err != AVERROR(EAGAIN)) {
            if (++f.badPackets > kMaxBadPackets) {
                av_packet_unref(f.packet);
                fail("decoding failed (" + avError(err) + ")");
                return false;
            }
        } else {
            f.badPackets = 0;
        }
    }
    av_packet_unref(f.packet);
    return true;
}

bool VideoDecoder::deliver(int64_t ptsUs, int64_t durUs, uint32_t gen) {
    Ff& f = *ff_;
    int slot = -1;
    {
        std::lock_guard lock(mutex_);
        // A seek arrived meanwhile, or the frame is from the way between the key frame and the target: not converted.
        if (gen != seekGen_ || seekTo_ >= 0 || ptsUs + durUs <= discardUntilUs_ || free_.empty()) return true;
        slot = free_.back();
        free_.pop_back();
    }
    const AVFrame* fr = f.frame;
    const int w = fr->width, h = fr->height;   // libavcodec has applied the cropping (1080p: 1080 rows, not 1088)
    const int matrix = matrixOf(fr->colorspace, h);
    const bool full = fullRangeOf(fr->color_range, fr->format);
    auto giveBack = [&] {
        std::lock_guard lock(mutex_);
        free_.push_back(slot);
    };
    if (w <= 0 || h <= 0) {
        giveBack();
        return true;
    }
    if (!f.sws || w != f.swsWidth || h != f.swsHeight || fr->format != f.swsFormat) {
        sws_freeContext(f.sws);
        f.sws = sws_getContext(w, h, static_cast<AVPixelFormat>(fr->format), w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr,
                               nullptr);
        f.swsWidth = w;
        f.swsHeight = h;
        f.swsFormat = fr->format;
        f.swsMatrix = -1;
        if (!f.sws) {
            giveBack();
            const char* name = av_get_pix_fmt_name(static_cast<AVPixelFormat>(fr->format));
            fail(std::format("no conversion from {} to BGRA", name ? name : "this pixel format"));
            return false;
        }
    }
    if (matrix != f.swsMatrix || full != f.swsFull) {
        // YUV with the stream's matrix and range in, full-range RGB out (what the Windows video processor does).
        sws_setColorspaceDetails(f.sws, sws_getCoefficients(matrix), full ? 1 : 0, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                                 1 << 16, 1 << 16);
        f.swsMatrix = matrix;
        f.swsFull = full;
    }
    VideoFormat vf = format();
    if (vf.width != w || vf.height != h || vf.bt709 != (matrix != SWS_CS_ITU601) || vf.fullRange != full) {
        const bool resized = vf.width != w || vf.height != h;
        vf.width = vf.texWidth = w;
        vf.height = vf.texHeight = h;
        vf.bt709 = matrix != SWS_CS_ITU601;
        vf.fullRange = full;
        {
            std::lock_guard lock(mutex_);
            format_ = vf;
        }
        if (resized) ST_LOG_INFO("video", "frames of {}x{}", w, h);
    }
    Slot& s = slots_[slot];
    const size_t row = static_cast<size_t>(w) * 4;
    if (s.pixels.size() != row * static_cast<size_t>(h)) {
        if (!s.pixels.empty()) slotGen_.fetch_add(1, std::memory_order_acq_rel);
        slotBytes_ += row * static_cast<size_t>(h) - s.pixels.size();   // modular: a smaller slot subtracts
        s.pixels.assign(row * static_cast<size_t>(h), 0);
    }
    uint8_t* dst[4] = {s.pixels.data(), nullptr, nullptr, nullptr};
    const int dstStride[4] = {static_cast<int>(row), 0, 0, 0};
    const bool ok = sws_scale(f.sws, fr->data, fr->linesize, 0, h, dst, dstStride) == h;
    std::lock_guard lock(mutex_);
    if (!ok || gen != seekGen_ || seekTo_ >= 0) {
        free_.push_back(slot);
        return true;
    }
    ready_.push_back({ptsUs, durUs, slot});
    if (seekStartedAt_ > 0) {
        const uint64_t took = audio::plat::tickMs() - seekStartedAt_;
        seekLatencyMs_.store(static_cast<double>(took), std::memory_order_relaxed);
        ST_LOG_DEBUG("video", "first frame {:.3f} s after the seek to {:.3f} s, {} ms", ptsUs / 1e6, seekTarget_ / 1e6, took);
        seekStartedAt_ = 0;
    }
    return true;
}

} // namespace st::video
