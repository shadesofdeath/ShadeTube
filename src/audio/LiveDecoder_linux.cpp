// LiveDecoder on Linux: FFmpeg's MPEG audio (layer I / II / III) and AAC decoders for the frames our parsers cut (see
// LiveDecoder.h). AAC arrives with its ADTS header, which FFmpeg's decoder reads itself (so HE-AAC's SBR / PS switch
// the output to the doubled rate / stereo after the first frames, as with the MFT). Output: interleaved float at the
// decoder's own rate, mono or stereo (more channels downmixed by libswresample).
#include "audio/LiveDecoder.h"

#include "core/Log.h"

#include <algorithm>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace st::audio {

struct LiveDecoder::Ff {
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    SwrContext* swr = nullptr;
    int swrRate = 0, swrFormat = -1;
    AVChannelLayout swrLayout{};
    std::vector<float> scratch;

    ~Ff() {
        swr_free(&swr);
        av_channel_layout_uninit(&swrLayout);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
    }

    // `frame` -> interleaved float, mono stays mono, more than two channels become stereo. Returns the channels out.
    int convert(std::vector<float>& out) {
        const int inChannels = frame->ch_layout.nb_channels;
        if (inChannels <= 0 || frame->sample_rate <= 0 || frame->nb_samples <= 0) return 0;
        const int outChannels = std::min(inChannels, 2);
        if (!swr || swrRate != frame->sample_rate || swrFormat != frame->format || av_channel_layout_compare(&swrLayout, &frame->ch_layout) != 0) {
            swr_free(&swr);
            av_channel_layout_uninit(&swrLayout);
            av_channel_layout_copy(&swrLayout, &frame->ch_layout);
            if (swrLayout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&swrLayout, inChannels);
            AVChannelLayout outLayout{};
            av_channel_layout_default(&outLayout, outChannels);
            const int r = swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_FLT, frame->sample_rate, &swrLayout,
                                              static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr);
            av_channel_layout_uninit(&outLayout);
            if (r < 0 || swr_init(swr) < 0) {
                swr_free(&swr);
                return -1;
            }
            swrRate = frame->sample_rate;
            swrFormat = frame->format;
        }
        const size_t old = out.size();
        out.resize(old + size_t(frame->nb_samples) * outChannels);
        auto* dst = reinterpret_cast<uint8_t*>(out.data() + old);
        const int n = swr_convert(swr, &dst, frame->nb_samples, const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
        out.resize(old + size_t(std::max(n, 0)) * outChannels);
        return n < 0 ? -1 : outChannels;
    }
};

LiveDecoder::LiveDecoder() = default;
LiveDecoder::~LiveDecoder() { close(); }

void LiveDecoder::close() {
    ff_.reset();
    opus_.reset();
    vorbis_.reset();
    key_ = 0;
    rate_ = channels_ = sourceChannels_ = skip_ = 0;
}

HRESULT LiveDecoder::open(const live::Frame& f, bool& unsupported) {
    close();
    unsupported = false;
    if (f.codec == live::Codec::Opus) {
        auto dec = std::make_unique<xiph::OpusPacketDecoder>();
        if (!dec->open(f.codecPrivate.data(), f.codecPrivate.size())) {
            unsupported = true;
            return MF_E_INVALIDMEDIATYPE;
        }
        rate_ = 48000;
        sourceChannels_ = dec->channels();
        skip_ = dec->head().preSkip;
        opus_ = std::move(dec);
    } else if (f.codec == live::Codec::Vorbis) {
        auto dec = std::make_unique<xiph::VorbisPacketDecoder>();
        if (!f.vorbis || !dec->open(f.vorbis->packets)) {
            unsupported = true;
            return MF_E_INVALIDMEDIATYPE;
        }
        rate_ = dec->sampleRate();
        sourceChannels_ = dec->channels();
        vorbis_ = std::move(dec);
    }
    if (opus_ || vorbis_) {
        channels_ = std::min<uint32_t>(sourceChannels_, 2);
        key_ = live::frameConfigKey(f);
        return S_OK;
    }
    AVCodecID id = AV_CODEC_ID_NONE;
    if (f.codec == live::Codec::Mpeg) id = f.layer == 3 ? AV_CODEC_ID_MP3 : f.layer == 2 ? AV_CODEC_ID_MP2 : AV_CODEC_ID_MP1;
    else if (f.codec == live::Codec::Aac) id = AV_CODEC_ID_AAC;
    if (id == AV_CODEC_ID_NONE || !f.sampleRate || !f.channels) {
        unsupported = true;
        return MF_E_INVALIDMEDIATYPE;
    }
    const AVCodec* codec = avcodec_find_decoder(id);
    if (!codec) {
        unsupported = true;
        return MF_E_TOPO_CODEC_NOT_FOUND;
    }
    auto ff = std::make_unique<Ff>();
    ff->codec = avcodec_alloc_context3(codec);
    ff->packet = av_packet_alloc();
    ff->frame = av_frame_alloc();
    if (!ff->codec || !ff->packet || !ff->frame) return E_OUTOFMEMORY;
    ff->codec->sample_rate = static_cast<int>(f.sampleRate);
    av_channel_layout_default(&ff->codec->ch_layout, static_cast<int>(f.channels));
    av_opt_set_int(ff->codec, "request_sample_fmt", AV_SAMPLE_FMT_FLT, 0);   // a hint; swresample converts the rest
    if (avcodec_open2(ff->codec, codec, nullptr) < 0) {
        unsupported = true;
        return MF_E_INVALIDMEDIATYPE;
    }
    ff_ = std::move(ff);
    rate_ = f.sampleRate;   // until the first decoded frame says otherwise (HE-AAC)
    channels_ = std::min<uint32_t>(f.channels, 2);
    key_ = live::frameConfigKey(f);
    return S_OK;
}

void LiveDecoder::flush() {
    if (ff_) avcodec_flush_buffers(ff_->codec);
    if (opus_) {
        opus_->reset();
        skip_ = opus_->head().preSkip;   // a new start: its first frames are the encoder's look-ahead again
    }
    if (vorbis_) vorbis_->reset();
}

HRESULT LiveDecoder::decode(const live::Frame& f, std::vector<float>& out) {
    if (opus_ || vorbis_) return decodeXiph(f, out);
    if (!ff_) return MF_E_NOT_INITIALIZED;
    Ff& d = *ff_;
    if (av_new_packet(d.packet, static_cast<int>(f.data.size())) < 0) return E_OUTOFMEMORY;
    std::copy(f.data.begin(), f.data.end(), d.packet->data);
    int r = avcodec_send_packet(d.codec, d.packet);
    av_packet_unref(d.packet);
    if (r < 0 && r != AVERROR(EAGAIN)) return E_FAIL;   // a damaged frame: the caller flushes and goes on
    for (;;) {
        r = avcodec_receive_frame(d.codec, d.frame);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
        if (r < 0) return E_FAIL;
        const uint32_t rate = static_cast<uint32_t>(d.frame->sample_rate);
        const int ch = d.convert(out);
        av_frame_unref(d.frame);
        if (ch < 0) return E_FAIL;
        if (ch > 0 && (rate != rate_ || static_cast<uint32_t>(ch) != channels_)) {
            rate_ = rate;
            channels_ = static_cast<uint32_t>(ch);
            ST_LOG_INFO("audio", "live decoder output changed: {} Hz, {} ch", rate_, channels_);
        }
    }
    return S_OK;
}

} // namespace st::audio
