// Decoder, the parts every platform shares (Decoder_win.cpp: Media Foundation; Decoder_linux.cpp: FFmpeg).
#include "audio/Decoder.h"

#include <algorithm>

namespace st::audio {

uint32_t RatePolicy::pick(uint32_t native) const {
    if (fixed) return fixed;
    if (native == 0 || accepted.empty() || std::find(accepted.begin(), accepted.end(), native) != accepted.end()) return native;
    uint32_t multiple = 0, above = 0, best = 0;
    for (const uint32_t r : accepted) {
        if (r > native && r % native == 0 && (!multiple || r < multiple)) multiple = r;
        if (r > native && (!above || r < above)) above = r;
        if (r > best) best = r;
    }
    return multiple ? multiple : above ? above : best;
}

} // namespace st::audio
