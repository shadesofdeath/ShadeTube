#pragma once
// The sample formats an FFmpeg encoder takes (the Linux tests that encode their own fixtures): through
// avcodec_get_supported_config from libavcodec 61.13 (FFmpeg 7.1) on, where AVCodec::sample_fmts is deprecated, through
// that field before. The list ends with AV_SAMPLE_FMT_NONE; nullptr = the encoder takes any format.
extern "C" {
#include <libavcodec/avcodec.h>
}

inline const AVSampleFormat* encoderSampleFormats(const AVCodecContext* c, const AVCodec* codec) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* formats = nullptr;
    int count = 0;
    if (avcodec_get_supported_config(c, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &formats, &count) < 0) return nullptr;
    return static_cast<const AVSampleFormat*>(formats);
#else
    (void)c;
    return codec->sample_fmts;
#endif
}
