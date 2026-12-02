#pragma once
// One compressed frame at a time (internal to st_audio) -> interleaved 32-bit float PCM: Media Foundation decoder MFTs
// for MPEG audio layer III (MP3 decoder MFT) and layer I / II (MPEG audio decoder MFT) and ADTS AAC incl. HE-AAC v1 / v2
// (AAC decoder MFT); the built-in libopus / libvorbis decoders (audio/XiphCodecs) for Ogg Opus and Ogg Vorbis, so those
// stations play on every Windows. Live streams have no container Media Foundation could open as a file, so the
// framing is ours (live::FrameParser, live::OggDemuxer). Opus and Vorbis come out at their own rate, mono or stereo
// (more channels are downmixed); Opus drops its pre-skip after every (re)start. Linux: FFmpeg's MP3 / MP2 / MP1 and
// AAC decoders (HE-AAC v1 / v2 included) instead of the MFTs, mono or stereo out (more channels downmixed).
//
// Not thread-safe: owned by one Track decode thread (COM initialised, MFStartup done by the engine on Windows).
#include "audio/LiveParsers.h"
#include "audio/XiphCodecs.h"

#include "audio/Platform.h"

#include <cstdint>
#include <memory>
#include <vector>

#ifdef _WIN32
#include <mftransform.h>
#include <wrl/client.h>
#endif

namespace st::audio {

class LiveDecoder {
public:
    LiveDecoder() = default;
    ~LiveDecoder() { close(); }
    LiveDecoder(const LiveDecoder&) = delete;
    LiveDecoder& operator=(const LiveDecoder&) = delete;

    // (Re)creates the decoder for the configuration of `f`. On failure `unsupported` says that no decoder on this
    // system accepts the format (as opposed to a transient error).
    HRESULT open(const live::Frame& f, bool& unsupported);
#ifdef _WIN32
    bool isOpen() const { return mft_ != nullptr || opus_ || vorbis_; }
#else
    bool isOpen() const { return ff_ != nullptr || opus_ || vorbis_; }
#endif
    uint64_t configKey() const { return key_; }   // live::frameConfigKey of the open configuration
    void close();

    // Decodes one frame, APPENDING interleaved floats to `out` in the current output format. The format can change
    // while the first frames decode (HE-AAC doubles the rate, parametric stereo turns mono into stereo).
    HRESULT decode(const live::Frame& f, std::vector<float>& out);
    void flush();   // forget the decoder state (the next frame does not continue the previous one)

    uint32_t sampleRate() const { return rate_; }
    uint32_t channels() const { return channels_; }

private:
    HRESULT decodeXiph(const live::Frame& f, std::vector<float>& out);

    std::unique_ptr<xiph::OpusPacketDecoder> opus_;
    std::unique_ptr<xiph::VorbisPacketDecoder> vorbis_;
    uint32_t sourceChannels_ = 0;   // built-in: the stream's channels (channels_ is what comes out)
    uint32_t skip_ = 0;             // Opus pre-skip frames still to drop
    std::vector<float> pcm_;

#ifdef _WIN32
    HRESULT chooseOutputType();
    HRESULT drain(std::vector<float>& out);

    Microsoft::WRL::ComPtr<IMFActivate> activate_;
    Microsoft::WRL::ComPtr<IMFTransform> mft_;
    Microsoft::WRL::ComPtr<IMFSample> outSample_;   // reused output sample (when the MFT does not allocate)
    uint64_t key_ = 0;
    bool floatOut_ = false;
    uint32_t bits_ = 0, rate_ = 0, channels_ = 0;
    bool mftAllocates_ = false;
    int64_t time_ = 0;   // 100 ns, running input timestamp
#else
    struct Ff;                // FFmpeg decoder + resampler (LiveDecoder_linux.cpp)
    std::unique_ptr<Ff> ff_;
    uint64_t key_ = 0;
    uint32_t rate_ = 0, channels_ = 0;
#endif
};

} // namespace st::audio
