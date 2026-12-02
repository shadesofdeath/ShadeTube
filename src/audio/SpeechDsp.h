#pragma once
// Speech processing for podcast episodes (internal to st_audio; tests use it too). The engine runs it on the current
// track when its StreamSource::speech asks for it (AudioEngine::setSpeech changes it while it plays):
//
//  - SilenceTrimmer ("Sessizliği kısalt"): pauses longer than keepHead + keepTail are shortened to that length — the
//    start of the pause (the voice dying away) and its end (the breath before the next word) stay, the middle goes.
//    Audio is judged in 5 ms chunks by their peak (quiet below -42 dBFS: room tone, not a music bed); a chunk is dropped
//    only when the keepTail chunks after it are quiet too, so the stage looks that far ahead and holds at most ~0.2 s.
//    It is a pull stage after the time stretcher: every block it hands out is contiguous in the track, with the track
//    position of its first frame, so positions stay exact (a dropped stretch ends the block; the next one starts after
//    it). takeDropped() / droppedTotal() count what was left out (the listener's time saved).
//  - VoiceBoost ("Ses netleştirme"): a speech curve (high pass at 70 Hz, -2.5 dB at 300 Hz, +3.5 dB presence at
//    2.8 kHz) and a gentle stereo-linked compressor (RMS, -24 dBFS threshold, 3:1 with a 6 dB knee, 8 ms attack,
//    150 ms release, +7 dB make-up: speech around -18 dBFS RMS keeps its level after the curve's headroom) so quiet and
//    loud voices come out closer. Peaks are the output limiter's job.
//
// Threading: one instance per thread (the engine thread).
#include "audio/ParametricEq.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

namespace st::audio {

struct SpeechDsp {
    bool trimSilence = false;
    bool voiceBoost = false;
    bool any() const { return trimSilence || voiceBoost; }
    bool operator==(const SpeechDsp&) const = default;
};

class SilenceTrimmer {
public:
    struct Params {
        float threshold = 0.0079f;   // peak of a quiet chunk (-42 dBFS)
        double chunkMs = 5;
        double keepHeadMs = 150;     // kept at the start of every pause
        double keepTailMs = 150;     // ... and at its end
    };
    // `pull(dst, frames, firstPos)` reads up to `frames` frames (interleaved) and returns how many; firstPos = the track
    // position of the first one.
    using Pull = std::function<size_t(float* dst, size_t frames, int64_t& firstPos)>;

    void configure(uint32_t sampleRate, uint32_t channels, Params params);       // clears on a change
    // (An overload, not a default argument: GCC needs Params' member initializers before the class ends.)
    void configure(uint32_t sampleRate, uint32_t channels) { configure(sampleRate, channels, Params{}); }
    void clear();                                                                  // seek, new track
    bool empty() const;                                                            // holds no frames
    // Up to `frames` frames, contiguous in the track; `firstPos` = the position of the first (-1 if none). `step`: track
    // positions per frame of the source (its playback speed). When `pull` has nothing and inputEnded() says the source is
    // done, what is held goes out as it is.
    size_t process(float* out, size_t frames, int64_t& firstPos, double step, const Pull& pull,
                   const std::function<bool()>& inputEnded);
    // Frames dropped since the last call.
    uint64_t takeDropped();
    uint64_t droppedTotal() const { return droppedTotal_; }

private:
    size_t held() const { return fpos_.size() - head_; }
    bool fill(size_t want, double step, const Pull& pull);   // false: the source had nothing
    void classify();
    void compact();

    uint32_t rate_ = 0, channels_ = 0;
    Params params_;
    size_t chunk_ = 0, keepHead_ = 0, keepTail_ = 0;   // chunk length in frames; kept chunks per pause end
    std::vector<float> buf_;          // held input, interleaved
    std::vector<double> fpos_;        // track position of each held frame
    size_t head_ = 0;                 // frames of buf_ already handed out or dropped
    std::deque<uint8_t> quiet_;       // classified chunks from head_ on (1 = quiet)
    size_t classified_ = 0;           // frames from head_ covered by quiet_
    size_t keepLeft_ = 0;             // frames at head_ decided "keep", not handed out yet
    size_t quietRun_ = 0;             // quiet chunks in a row up to head_
    uint64_t dropped_ = 0, droppedTotal_ = 0;
    std::vector<float> scratch_;
};

class VoiceBoost {
public:
    void configure(uint32_t sampleRate, uint32_t channels);   // resets on a change
    void reset();
    void process(float* interleaved, size_t frames);           // in place
    // The compressor's gain reduction at the end of the last block (dB, >= 0; tests).
    double reductionDb() const { return grDb_; }

private:
    uint32_t rate_ = 0, channels_ = 0;
    ParametricEq eq_;
    double env_ = 0;                  // mean square (RMS detector)
    double grDb_ = 0;                 // smoothed gain reduction
    double envCoef_ = 0, attack_ = 0, release_ = 0;
    float makeup_ = 1.f;
};

} // namespace st::audio
