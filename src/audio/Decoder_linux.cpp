// Decoder on Linux: the built-in Xiph path (Ogg / WebM Opus and Vorbis), else FFmpeg — libavformat over the buffer
// (audio/FfmpegIo), libavcodec, libswresample to interleaved float stereo at the rate the RatePolicy picks. Covers what
// Media Foundation decodes on Windows (AAC / ALAC in MP4, MP3, FLAC, WAV, WMA, Matroska with other codecs...).
#include "audio/Decoder.h"

#include "audio/FfmpegIo.h"
#include "audio/Fmp4Index.h"
#include "audio/ProgressiveBuffer.h"
#include "audio/XiphDecoder.h"
#include "core/Log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace st::audio {

namespace {

constexpr int64_t kMaxEndTrim = 8192;   // frames of encoder padding an MP4's duration may cut off at the end

constexpr int kMaxBadPackets = 64;   // corrupt packets in a row before the stream counts as broken

std::string avError(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof buf);
    return buf;
}

// FFmpeg logs to stderr by default; once per process: only real errors, into our log.
void quietFfmpeg() {
    static const bool once = [] {
        av_log_set_level(AV_LOG_ERROR);
        av_log_set_callback([](void*, int level, const char* fmt, va_list args) {
            if (level > AV_LOG_ERROR) return;
            char line[512];
            vsnprintf(line, sizeof line, fmt, args);
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            if (!s.empty()) ST_LOG_DEBUG("ffmpeg", "{}", s);
        });
        return true;
    }();
    (void)once;
}

} // namespace

// The FFmpeg state of one open stream.
struct Decoder::Ff {
    std::unique_ptr<FfmpegIo> io;
    AVFormatContext* fmt = nullptr;
    AVCodecContext* codec = nullptr;
    SwrContext* swr = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    int stream = -1;
    AVRational timeBase{1, 1};
    uint32_t outRate = 0;
    int64_t originHns = 0;     // the stream's first presentable sample (MP3: after the LAME header's encoder delay)
    int64_t prerollHns = 0;    // seeks start this much earlier (lossy codecs: MDCT overlap, MP3's bit reservoir)
    int64_t endFrame = -1;     // MP4: the last frame + 1 by the container's duration (encoder padding after it), -1 = none
    int64_t firstPacketTs = AV_NOPTS_VALUE;   // the stream's first packet (seeks to the start go back to it)
    bool firstPacketUnknown = false;          // a seek came before the first read: the first packet is never seen
    // The resampler's input as configured (re-made when a frame comes in another layout / format / rate).
    int swrRate = 0, swrFormat = -1;
    AVChannelLayout swrLayout{};
    // Output position: the time stamp of the next output frame (hns), from the first frame after an open / seek on.
    int64_t baseHns = -1;
    int64_t produced = 0;      // output frames since baseHns
    bool inputDone = false;    // av_read_frame reached the end (the decoder is being drained)
    bool decoderDone = false;  // the decoder is drained (the resampler is flushed next)
    int badPackets = 0;

    ~Ff() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        swr_free(&swr);
        av_channel_layout_uninit(&swrLayout);
        avcodec_free_context(&codec);
        if (fmt) avformat_close_input(&fmt);   // frees fmt, never the custom AVIOContext
        io.reset();
    }

    HRESULT ioFailure(int err) const {
        if (io && io->interrupted()) return E_ABORT;
        if (io && io->failed()) return MF_E_NET_READ;
        return err == AVERROR(ENOMEM) ? E_OUTOFMEMORY : E_FAIL;
    }

    // Converts `f` (or flushes the resampler when null) and appends the result; false on a resampler failure.
    bool convert(const AVFrame* f, std::vector<float>& out) {
        if (f) {
            AVChannelLayout layout{};
            if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || f->ch_layout.nb_channels <= 0)
                av_channel_layout_default(&layout, std::max(1, f->ch_layout.nb_channels > 0 ? f->ch_layout.nb_channels : codec->ch_layout.nb_channels));
            else
                av_channel_layout_copy(&layout, &f->ch_layout);
            if (!swr || swrRate != f->sample_rate || swrFormat != f->format || av_channel_layout_compare(&layout, &swrLayout) != 0) {
                // A change mid-stream (rare: HE-AAC signalled late): the frames still in the old resampler are lost.
                swr_free(&swr);
                AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
                if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLT, static_cast<int>(outRate), &layout,
                                        static_cast<AVSampleFormat>(f->format), f->sample_rate, 0, nullptr) < 0 ||
                    swr_init(swr) < 0) {
                    av_channel_layout_uninit(&layout);
                    swr_free(&swr);
                    return false;
                }
                swrRate = f->sample_rate;
                swrFormat = f->format;
                av_channel_layout_uninit(&swrLayout);
                av_channel_layout_copy(&swrLayout, &layout);
            }
            av_channel_layout_uninit(&layout);
        }
        if (!swr) return true;
        const int inSamples = f ? f->nb_samples : 0;
        const int room = swr_get_out_samples(swr, inSamples);
        if (room <= 0) return true;
        const size_t old = out.size();
        out.resize(old + static_cast<size_t>(room) * 2);
        uint8_t* dst = reinterpret_cast<uint8_t*>(out.data() + old);
        const int n = swr_convert(swr, &dst, room, f ? const_cast<const uint8_t**>(f->extended_data) : nullptr, inSamples);
        if (n < 0) {
            out.resize(old);
            return false;
        }
        out.resize(old + static_cast<size_t>(n) * 2);
        produced += n;
        return true;
    }
};

Decoder::Decoder() = default;
Decoder::~Decoder() { close(); }

bool Decoder::isOpen() const { return ff_ != nullptr || xiph_ != nullptr; }

float Decoder::tagGainDb() const {
    if (xiph_)
        if (const auto g = xiph_->replayGainDb()) return *g;
    return std::numeric_limits<float>::quiet_NaN();
}

HRESULT Decoder::open(const std::shared_ptr<ProgressiveBuffer>& buffer, const std::string& mimeType, bool& unsupported,
                      const RatePolicy& rates) {
    close();
    unsupported = false;
    quietFfmpeg();

    // Built-in first: Ogg and WebM / Matroska with Opus or Vorbis decode there (as on Windows).
    HRESULT hr = S_OK;
    if (const XiphDecoder::Kind kind = XiphDecoder::probe(*buffer, hr); kind != XiphDecoder::Kind::None) {
        auto xiph = std::make_unique<XiphDecoder>();
        hr = xiph->open(buffer, kind, rates);
        if (hr == S_OK) {
            sampleRate_ = xiph->sampleRate();
            channels_ = xiph->channels();
            durationHns_ = xiph->durationHns();
            xiph_ = std::move(xiph);
            return S_OK;
        }
        if (hr == E_ABORT || hr == MF_E_NET_READ) return hr;
        if (FAILED(hr)) ST_LOG_WARN("audio", "built-in decoder failed (hr=0x{:08X}); trying FFmpeg", static_cast<uint32_t>(hr));
    } else if (FAILED(hr)) {
        return hr;
    }

    std::string mime = mimeType.substr(0, mimeType.find(';'));
    while (!mime.empty() && mime.back() == ' ') mime.pop_back();

    // A fragmented MP4 whose track has an edit list: read with the edit list freed and the edit applied here, exactly
    // as the Media Foundation path does (Decoder_win.cpp), so both platforms agree on positions.
    editHns_ = 0;
    std::shared_ptr<ByteStreamView> view;
    if (mime.empty() || mime.find("mp4") != std::string::npos || mime.find("m4a") != std::string::npos) {
        const int64_t length = buffer->length();
        std::vector<uint8_t> head(static_cast<size_t>(std::clamp<int64_t>(length, 0, 64 * 1024)));
        const auto status = head.empty() ? ProgressiveBuffer::ReadStatus::Ok : buffer->read(0, head.data(), head.size());
        if (status == ProgressiveBuffer::ReadStatus::Interrupted) return E_ABORT;
        if (status != ProgressiveBuffer::ReadStatus::Ok) return MF_E_NET_READ;
        if (!head.empty()) {
            if (auto fix = freeFragmentedEditList(head)) {
                view = std::make_shared<ByteStreamView>();
                view->head = std::move(fix->init);
                view->bodyOffset = fix->bodyOffset;
                editHns_ = fix->editUs * 10;
                ST_LOG_INFO("audio", "fragmented MP4 with an edit list ({:.1f} ms): read with the edit list freed", fix->editUs / 1000.0);
            }
        }
    }

    auto ff = std::make_unique<Ff>();
    ff->io = std::make_unique<FfmpegIo>(buffer, view);
    ff->fmt = avformat_alloc_context();
    ff->packet = av_packet_alloc();
    ff->frame = av_frame_alloc();
    if (!ff->io->context() || !ff->fmt || !ff->packet || !ff->frame) return E_OUTOFMEMORY;
    ff->fmt->pb = ff->io->context();
    ff->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    int err = avformat_open_input(&ff->fmt, nullptr, nullptr, nullptr);
    if (err < 0) {
        ff->fmt = nullptr;   // freed by avformat_open_input on failure
        hr = ff->ioFailure(err);
        unsupported = hr != E_ABORT && hr != MF_E_NET_READ;
        if (unsupported) ST_LOG_WARN("audio", "FFmpeg cannot open the {} stream: {}", mime.empty() ? "media" : mime, avError(err));
        return unsupported ? MF_E_UNSUPPORTED_FORMAT : hr;
    }
    err = avformat_find_stream_info(ff->fmt, nullptr);
    if (err < 0 && (ff->io->interrupted() || ff->io->failed())) return ff->ioFailure(err);
    const AVCodec* codec = nullptr;
    ff->stream = av_find_best_stream(ff->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (ff->stream < 0) {
        unsupported = true;   // no audio stream, or none FFmpeg decodes
        ST_LOG_WARN("audio", "no playable audio stream ({})", avError(ff->stream));
        return ff->stream == AVERROR_DECODER_NOT_FOUND ? MF_E_TOPO_CODEC_NOT_FOUND : MF_E_INVALIDSTREAMNUMBER;
    }
    for (unsigned i = 0; i < ff->fmt->nb_streams; ++i)
        if (static_cast<int>(i) != ff->stream) ff->fmt->streams[i]->discard = AVDISCARD_ALL;   // cover art, video
    AVStream* st = ff->fmt->streams[ff->stream];
    ff->timeBase = st->time_base;
    ff->codec = avcodec_alloc_context3(codec);
    if (!ff->codec) return E_OUTOFMEMORY;
    if (avcodec_parameters_to_context(ff->codec, st->codecpar) < 0) return E_FAIL;
    ff->codec->pkt_timebase = st->time_base;
    if ((err = avcodec_open2(ff->codec, codec, nullptr)) < 0) {
        unsupported = true;
        ST_LOG_WARN("audio", "FFmpeg cannot decode {}: {}", codec->name, avError(err));
        return MF_E_TOPO_CODEC_NOT_FOUND;
    }
    // Positions start at the first presentable sample: FFmpeg puts it at start_time (an MP3's LAME header: the encoder
    // delay, which the decoder drops itself).
    if (st->start_time != AV_NOPTS_VALUE && st->start_time > 0)
        ff->originHns = av_rescale_q(st->start_time, st->time_base, AVRational{1, 10'000'000});
    // Lossy codecs need what precedes a seek target to decode it right (AAC's overlap, MP3's bit reservoir): seeks
    // start a little earlier, the Track drops what lies before the target (as Media Foundation's key-frame seeks do).
    if (const AVCodecDescriptor* d = avcodec_descriptor_get(st->codecpar->codec_id); !d || (d->props & AV_CODEC_PROP_LOSSY))
        ff->prerollHns = 2'000'000;   // 200 ms
    const uint32_t nativeRate = static_cast<uint32_t>(std::max(0, st->codecpar->sample_rate));
    const uint32_t target = rates.pick(nativeRate);
    ff->outRate = target ? target : nativeRate;
    if (ff->outRate == 0) {
        unsupported = true;
        return MF_E_INVALIDMEDIATYPE;
    }
    sampleRate_ = ff->outRate;
    channels_ = 2;
    durationHns_ = 0;
    if (ff->fmt->duration > 0 && ff->fmt->duration != AV_NOPTS_VALUE) durationHns_ = ff->fmt->duration * 10;   // AV_TIME_BASE = 1 MHz
    else if (st->duration > 0 && st->duration != AV_NOPTS_VALUE)
        durationHns_ = av_rescale_q(st->duration, st->time_base, AVRational{1, 10'000'000});
    const std::string container = ff->fmt->iformat && ff->fmt->iformat->name ? ff->fmt->iformat->name : "";
    // An MP3 with a LAME / Info header: FFmpeg 8's demuxer (libavformat 62) gives the exact length (the frames minus
    // the encoder delay and padding); older ones the whole frames, the delay included. The run-time library decides
    // (an AppImage or Flatpak brings its own FFmpeg).
    if (container == "mp3" && ff->originHns > 0 && (avformat_version() >> 16) < 62)
        durationHns_ = std::max<int64_t>(0, durationHns_ - ff->originHns);
    if (editHns_ > 0) durationHns_ = std::max<int64_t>(0, durationHns_ - editHns_);
    // MP4 / M4A: the container's duration is exact (its edit list, or the samples' durations): what an encoder padded
    // the last packet with is dropped (gapless ends), as long as that is less than a few packets (a duration that
    // looks wrong trims nothing).
    if (container.find("mp4") != std::string::npos && durationHns_ > 0)
        ff->endFrame = (durationHns_ * static_cast<int64_t>(ff->outRate) + 5'000'000) / 10'000'000;
    ST_LOG_DEBUG("audio", "FFmpeg: {} {} Hz {} ch -> {} Hz stereo, {:.1f} s", codec->name, nativeRate,
                 st->codecpar->ch_layout.nb_channels, ff->outRate, durationHns_ / 1e7);
    ff_ = std::move(ff);
    return S_OK;
}

void Decoder::close() {
    xiph_.reset();
    editHns_ = 0;
    ff_.reset();
}

HRESULT Decoder::seek(int64_t hns) {
    if (xiph_) return xiph_->seek(hns);
    if (!ff_) return MF_E_NOT_INITIALIZED;
    Ff& f = *ff_;
    const int64_t from = hns > 0 ? std::max<int64_t>(0, hns - f.prerollHns) : 0;
    if (f.firstPacketTs == AV_NOPTS_VALUE) f.firstPacketUnknown = true;
    f.io->clearInterrupted();
    int err = -1;
    if (from == 0) {
        // The very start (a pre-roll reaching before it too): the first packet itself, which may lie before 0 (an
        // MP4's priming packet), so the container's priming is dropped again exactly as at the open.
        err = av_seek_frame(f.fmt, f.stream, f.firstPacketTs != AV_NOPTS_VALUE ? f.firstPacketTs : -1, AVSEEK_FLAG_BACKWARD);
        if (err < 0 && !f.io->interrupted() && !f.io->failed()) err = av_seek_frame(f.fmt, f.stream, 0, AVSEEK_FLAG_BACKWARD);
    } else {
        const int64_t target = av_rescale_q(from + editHns_ + f.originHns, AVRational{1, 10'000'000}, f.timeBase);   // media time
        err = av_seek_frame(f.fmt, f.stream, target, AVSEEK_FLAG_BACKWARD);
        if (err < 0 && !f.io->interrupted() && !f.io->failed())
            err = av_seek_frame(f.fmt, f.stream, target, AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
    }
    if (err < 0) return f.ioFailure(err);
    avcodec_flush_buffers(f.codec);
    swr_free(&f.swr);
    f.baseHns = -1;
    f.produced = 0;
    f.inputDone = f.decoderDone = false;
    f.badPackets = 0;
    return S_OK;
}

Decoder::Status Decoder::read(std::vector<float>& out, int64_t& timestampHns, bool& formatChanged, HRESULT& hr) {
    timestampHns = -1;
    formatChanged = false;
    if (xiph_) return xiph_->read(out, timestampHns, hr);
    if (!ff_) {
        hr = MF_E_NOT_INITIALIZED;
        return Status::Error;
    }
    Ff& f = *ff_;
    hr = S_OK;
    const size_t old = out.size();
    int64_t firstHns = -1;   // media time of the first frame appended now
    auto stamp = [&] {
        if (firstHns < 0 && f.baseHns >= 0) firstHns = f.baseHns + f.produced * 10'000'000 / static_cast<int64_t>(f.outRate);
    };
    Status status = Status::Ok;
    for (;;) {
        // A decoded frame waiting?
        int err = f.decoderDone ? AVERROR_EOF : avcodec_receive_frame(f.codec, f.frame);
        if (err == 0) {
            if (f.baseHns < 0) {
                int64_t pts = f.frame->best_effort_timestamp;
                if (pts == AV_NOPTS_VALUE) pts = f.frame->pts;
                f.baseHns = pts == AV_NOPTS_VALUE ? 0 : av_rescale_q(pts, f.timeBase, AVRational{1, 10'000'000});
                f.produced = 0;
            }
            stamp();
            const bool ok = f.convert(f.frame, out);
            av_frame_unref(f.frame);
            if (!ok) {
                hr = E_FAIL;
                return Status::Error;
            }
            if (out.size() > old) break;
            continue;
        }
        if (err == AVERROR_EOF) {
            if (!f.decoderDone) f.decoderDone = true;
            stamp();
            f.convert(nullptr, out);   // the resampler's last frames
            status = Status::EndOfStream;
            break;
        }
        if (err != AVERROR(EAGAIN)) {
            hr = E_FAIL;
            return Status::Error;
        }
        // The decoder wants input.
        if (f.inputDone) {
            avcodec_send_packet(f.codec, nullptr);   // drain
            continue;
        }
        err = av_read_frame(f.fmt, f.packet);
        if (err == AVERROR_EOF || (err < 0 && avio_feof(f.fmt->pb) && !f.io->interrupted() && !f.io->failed())) {
            f.inputDone = true;
            avcodec_send_packet(f.codec, nullptr);
            continue;
        }
        if (err < 0) {
            hr = f.ioFailure(err);
            return Status::Error;
        }
        if (f.packet->stream_index != f.stream) {
            av_packet_unref(f.packet);
            continue;
        }
        if (f.firstPacketTs == AV_NOPTS_VALUE && !f.firstPacketUnknown) f.firstPacketTs = f.packet->pts != AV_NOPTS_VALUE ? f.packet->pts : f.packet->dts;
        err = avcodec_send_packet(f.codec, f.packet);
        av_packet_unref(f.packet);
        if (err < 0 && err != AVERROR(EAGAIN)) {
            if (++f.badPackets > kMaxBadPackets) {   // a corrupt packet is skipped; a run of them is a broken stream
                hr = E_FAIL;
                return Status::Error;
            }
        } else {
            f.badPackets = 0;
        }
    }
    if (out.size() > old && firstHns >= 0) {
        firstHns -= f.originHns;
        timestampHns = firstHns;
        if (editHns_ > 0) {
            // The freed edit list: presentation time = media time - the edit; what lies before 0 is the priming.
            int64_t p = firstHns - editHns_;
            const size_t frames = (out.size() - old) / 2;
            if (p < 0) {
                const size_t drop = std::min<size_t>(frames, static_cast<size_t>((-p * static_cast<int64_t>(sampleRate_) + 5'000'000) / 10'000'000));
                out.erase(out.begin() + static_cast<ptrdiff_t>(old), out.begin() + static_cast<ptrdiff_t>(old + drop * 2));
                p = drop < frames ? 0 : -1;
            }
            timestampHns = p;
        }
        // MP4: the encoder's padding after the container's end.
        if (f.endFrame >= 0 && out.size() > old && timestampHns >= 0) {
            const int64_t first = (timestampHns * static_cast<int64_t>(sampleRate_) + 5'000'000) / 10'000'000;
            const int64_t frames = static_cast<int64_t>((out.size() - old) / 2);
            const int64_t over = first + frames - f.endFrame;
            if (over > 0 && first + frames - std::max(first, f.endFrame) <= kMaxEndTrim)
                out.resize(old + static_cast<size_t>(std::max<int64_t>(0, frames - over)) * 2);
        }
        if (out.size() == old) timestampHns = -1;
    }
    return status;
}

} // namespace st::audio
