#pragma once
// AutoMix: DJ-style, beat-matched transitions between songs (internal to st_audio; tests/automix). The engine
// (AudioEngine) runs it for a preloaded track whose StreamSource::transition is Transition::AutoMix.
//
//   1. Analysis (analyze, on a worker: decodeMono reads the outgoing song's last kTailSeconds and the incoming song's
//      first kHeadSeconds, mono at kRate). Tempo from audio/Tempo's estimator; a fine onset function (spectral flux,
//      256-point frames every 16 samples = 1.45 ms, the low band weighted up) gives the beat phase, and the beats found
//      near the grid (parabolic peaks) refine phase and period by least squares. Where the beat is steady (each beat's
//      peak stands out of its surroundings and is not much weaker than the song's typical beat) is the steady span:
//      silence, speech and beatless intros / outros fall outside it. Downbeats: the beat of four where the low band
//      hits hardest and the sound changes most. Each bar's level and how much the sound changes at its start (8 band
//      levels, compared over two bars) mark phrase starts.
//   2. Plan (plan): the incoming song's tempo factor to match the outgoing one (within kMaxStretch, or at half / double
//      tempo), the overlap (8 bars, else 16, else 4: the first that fits in 7-24.5 s and in both songs), the incoming
//      song's mix-in point (its
//      first downbeat of steady beat) and the outgoing song's mix-out point (the latest phrase-start downbeat, at or
//      after `earliest`, whose overlap ends by its music's end: the steady beat's end, before a fade-out). No plan
//      (Plan::ok false, the reason given): no steady beat, tempos too far apart, songs too short, nothing fits.
//   3. Mixer: the transition itself. The incoming song plays from its mix-in point at the plan's tempo factor
//      (audio/TimeStretch, driven by the engine), beat-aligned with the outgoing one, which plays as it is. Both run
//      through a Linkwitz-Riley crossover (kCrossoverHz): their highs cross with equal-power curves over the overlap;
//      the lows come from one song at a time and swap on the middle downbeat (a quarter-power-preserving swap within
//      the half beat before it), so two kicks never stack. The outgoing song enters its crossover over one beat (its
//      low band's phase shift faded in, not switched); the incoming song starts silent. After the overlap the
//      incoming song's tempo returns to 1 over `ramp` seconds (at most 0.5 % a second) and it keeps running through
//      its crossover (an allpass with both bands at 1) until the engine's next fade boundary (pause, seek, open...).
//      release() finishes an overlap early (within the given time) without a jump.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace st::audio {
class ProgressiveBuffer;
}

namespace st::audio::automix {

inline constexpr uint32_t kRate = 11025;          // analysis rate (mono)
inline constexpr double kHeadSeconds = 40;        // the incoming song's start that is analysed
inline constexpr double kTailSeconds = 50;        // the outgoing song's end that is analysed
inline constexpr double kMaxStretch = 0.08;       // tempo factors beatmatching accepts: 1 +- this
inline constexpr double kCrossoverHz = 160;       // bass swap: below this, one song at a time
inline constexpr double kMinOverlap = 7, kMaxOverlap = 24.5;   // s
inline constexpr double kMaxInSkip = 40;          // the incoming song starts at most this far in (s)
inline constexpr double kRampPerSecond = 0.005;   // tempo change after the overlap (0.5 % a second at most)

// One stretch of a song (song times in seconds).
struct Grid {
    double from = 0, to = 0;               // what was analysed
    double soundFrom = 0, soundTo = 0;     // first / last sound above -50 dBFS
    double bpm = 0;                        // 0 = no steady beat
    double confidence = 0;                 // the tempo estimate's
    double period = 0;                     // s per beat (refined)
    double phase = 0;                      // a beat's time on the grid
    double steadyFrom = 0, steadyTo = 0;   // the span with a steady beat
    int downbeat = 0;                      // bars start at phase + (downbeat + 4 i) * period
    std::vector<double> bars;              // downbeats inside the steady span
    std::vector<float> barDb;              // each bar's level (dB RMS)
    std::vector<float> barChange;          // how much the sound changes at the bar's start
    std::vector<char> phrase;              // the bar starts a phrase (a clear change)
    std::vector<double> beats;             // beats found in the audio (parabolic peaks; diagnostics / tests)
    double gridErrorMs = 0;                // RMS distance of those beats to the grid
};

// Which run of steady beat becomes the steady span: the longest, the first (an incoming song's start) or the last (an
// outgoing song's end); runs shorter than four bars don't count.
enum class Span { Longest, First, Last };
// `mono` at kRate; `startSec` = the song time of mono[0].
Grid analyze(const float* mono, size_t frames, double startSec, Span span = Span::Longest);

struct Plan {
    bool ok = false;
    std::string reason;                    // why there is no plan (log text)
    double outAt = 0;                      // the outgoing song's mix-out point (song time, a downbeat)
    double inAt = 0;                       // the incoming song's mix-in point (song time, a downbeat)
    int bars = 0;                          // overlap in the outgoing song's bars
    double length = 0;                     // overlap (s; the outgoing song plays at 1x)
    double speed = 1;                      // the incoming song's tempo factor during the overlap
    double beat = 0;                       // the outgoing song's beat (s)
    double swapAt = 0, swapLength = 0;     // the bass swap window (s from the start)
    double entry = 0;                      // the outgoing song's way into its crossover (s from the start)
    double ramp = 0;                       // after the overlap: tempo factor back to 1 over this (s)
    double outBpm = 0, inBpm = 0;
};

// `outDuration`: the outgoing song's length (s); `earliest`: the first song time its mix may start at;
// `inDuration`: the incoming song's length (s, 0 = unknown).
Plan plan(const Grid& out, double outDuration, double earliest, const Grid& in, double inDuration);

// The incoming song's beats over the overlap (and a beat either side) as frames at `rate`: TimeStretch's anchors.
std::vector<int64_t> beatFrames(const Grid& in, const Plan& p, uint32_t rate);

// Two-way Linkwitz-Riley crossover (4th order) per channel: low + high is an allpass with a flat response, so a song
// can keep running through it with both bands at 1. `engaged`: the engine's path for that song runs through it.
class Crossover {
public:
    void configure(uint32_t rate, uint32_t channels);   // resets the state on a change
    void reset();                                       // clears the state, disengages
    void engage() { engaged_ = true; }
    bool engaged() const { return engaged_; }
    // One frame: `in` (channels samples) into `lo` / `hi`.
    void split(const float* in, float* lo, float* hi);
    // Both bands at 1 (the allpass) over `frames` interleaved frames, in place.
    void pass(float* p, size_t frames);

private:
    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    };
    Biquad lp_, hp_;
    std::vector<double> z_;   // [channel][stage 0..3][2]: lp, lp, hp, hp (transposed direct form II)
    uint32_t rate_ = 0, channels_ = 0;
    bool engaged_ = false;
};

// The gains at one moment of a transition (tests check their continuity).
struct Gains {
    float outLo = 1, outHi = 1;   // the outgoing song's bands
    float inLo = 0, inHi = 0;     // the incoming song's
    float entry = 1;              // how far the outgoing song is into its crossover (0 = direct)
};

class Mixer {
public:
    // Starts a transition per `p` at the output `rate`; `outEngaged`: the outgoing song already runs through its
    // crossover (an earlier AutoMix), so it needs no way in.
    void start(const Plan& p, uint32_t rate, uint32_t channels, bool outEngaged);
    void stop();                            // forget it (a fade boundary)
    bool running() const { return running_; }
    bool overlapping() const { return running_ && t_ < end_; }   // the outgoing song is still audible
    bool ramping() const { return running_ && tempo() != 1.0; }
    double tempo() const { return tempoAt(t_); }   // the incoming song's tempo factor now
    double tempoAt(int64_t t) const;
    int64_t elapsed() const { return t_; }   // output frames since the start
    int64_t overlapFrames() const { return end_; }
    Gains gainsAt(int64_t t) const;
    // Ends the overlap within `seconds` from now (speed change, a stall): the outgoing song fades out, the incoming one's
    // bands come up from where they are; the tempo ramp starts now.
    void release(double seconds);

    // One block of the overlap: `in` = the incoming song's next `frames` frames (overwritten with the mix), `out` = the
    // outgoing song's (`have` of them; silence past that). `gainIn` / `gainOut`: their loudness gains (linear). Both
    // crossovers are the engine's per-song paths.
    void mix(float* in, size_t frames, const float* out, size_t have, float gainIn, float gainOut, Crossover& inPath,
             Crossover& outPath);
    // The outgoing song alone into `dst` (the incoming one ended or stalls): its part of the mix, nothing else.
    void mixOutOnly(float* dst, size_t frames, const float* out, size_t have, float gainOut, Crossover& outPath);
    // Advances the clock without audio (the incoming song's tempo ramp after the overlap).
    void advance(size_t frames) { t_ += static_cast<int64_t>(frames); }

private:
    float outSample(const Gains& g, float direct, float lo, float hi) const;

    bool running_ = false;
    uint32_t rate_ = 0, channels_ = 0;
    int64_t t_ = 0;
    int64_t length_ = 0, end_ = 0;          // the planned overlap; where it ends (earlier after release())
    int64_t swap0_ = 0, swap1_ = 0, entry_ = 0;
    double speed_ = 1;
    int64_t rampFrom_ = 0, ramp_ = 0;       // tempo ramp start / length (frames)
    bool outEngaged_ = false;
    bool released_ = false;
    int64_t releaseAt_ = 0, releaseLen_ = 1;
    Gains frozen_;                          // the gains when released
    std::vector<float> lo_, hi_;            // one frame's bands (channels)
};

// Decodes mono at kRate from song time `fromSec` (negative: that far before the end) for up to `seconds` of the stream in
// `buffer` (shared with the playing track: reads block until the bytes are there, so the engine waits until they are).
// Blocking; the calling thread must have COM and Media Foundation started. `cancel` set: stops early ("cancelled").
struct Decoded {
    std::vector<float> mono;
    double from = 0;          // song time of mono[0]
    double duration = 0;      // the stream's length (s, 0 = unknown)
    std::string error;        // empty = ok
};
Decoded decodeMono(const std::shared_ptr<ProgressiveBuffer>& buffer, const std::string& mimeType, double fromSec, double seconds,
                   const std::atomic<bool>* cancel);

} // namespace st::audio::automix
