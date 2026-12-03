// LiveDecoder, the part every platform shares: the built-in Opus / Vorbis packets (LiveDecoder_win.cpp: Media
// Foundation MFTs for MPEG audio and AAC; LiveDecoder_linux.cpp: FFmpeg's decoders).
#include "audio/LiveDecoder.h"

#include <algorithm>

namespace st::audio {

HRESULT LiveDecoder::decodeXiph(const live::Frame& f, std::vector<float>& out) {
    pcm_.clear();
    const int frames = opus_ ? opus_->decode(f.data.data(), f.data.size(), pcm_) : vorbis_->decode(f.data.data(), f.data.size(), pcm_);
    if (frames < 0) return E_FAIL;
    size_t from = 0;
    if (skip_ > 0) {
        from = std::min<size_t>(skip_, static_cast<size_t>(frames));
        skip_ -= static_cast<uint32_t>(from);
    }
    const size_t n = static_cast<size_t>(frames) - from;
    if (n == 0) return S_OK;
    const float* src = pcm_.data() + from * sourceChannels_;
    if (sourceChannels_ <= 2) out.insert(out.end(), src, src + n * sourceChannels_);
    else xiph::appendStereo(src, n, sourceChannels_, out);
    return S_OK;
}

} // namespace st::audio
