#pragma once
// A view of a ProgressiveBuffer instead of the whole file (internal to st_audio / st_video): the stream is `head` (from
// memory) followed by the buffer from `bodyOffset` to its end. Used for a fragmented MP4 whose edit list is freed
// (audio/Fmp4Index) and for video mode's seeks in a fragmented MP4 (video/Fmp4Index). Read through audio/MfByteStream
// (Windows) or audio/FfmpegIo (Linux).
#include <cstdint>
#include <vector>

namespace st::audio {

struct ByteStreamView {
    std::vector<uint8_t> head;
    int64_t bodyOffset = 0;
};

} // namespace st::audio
