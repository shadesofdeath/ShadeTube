#pragma once
// Headphone crossfeed (internal to st_audio; Ayarlar › Ses › Crossfeed, docs/DEVELOPMENT.md "Headphone crossfeed").
//
// On headphones each ear hears only its own channel, so an instrument panned hard to one side (common on old stereo
// records) sits inside one ear, which sounds unnatural and tires on long listening. From loudspeakers both ears hear
// both speakers: the far ear a little later and with less treble, the head shadowing it. Crossfeed puts that back
// (B. B. Bauer's stereophonic-to-binaural network, 1961): each channel gets a low-passed, slightly delayed, attenuated
// copy of the other one.
//
// Design (per channel pair, double precision): the cross path X is a first-order low-pass (bilinear, prewarped, so its
// -3 dB corner is exact at any sample rate) at the preset's level g; the direct path is its complement 1 - X, a
// first-order high shelf (1 - g in the bass, 1 in the treble). So
//     L' = L + X·(R - L)        R' = R - X·(R - L)
// one filter on the difference signal. L' + R' = L + R: a centred (mono) sound passes bit for bit and the mono mix
// the visualizer reads is unchanged; only the side signal narrows, most in the bass ((1 - 2g) at DC, 1 in the treble).
// The cross path's delay is the low-pass's own group delay, 1 / (2π·fc) in the bass (227 µs at 700 Hz, 245 µs at
// 650 Hz): about the interaural delay of a loudspeaker 30° off centre. No separate delay line: a pure delay on top
// would comb the side signal around 1-3 kHz. The presets are libbs2b's (Boris Mikhaylov's Bauer DSP): its corner and
// its feed level, the direct-to-cross difference in the bass, 20·log10((1 - g) / g). bs2b normalises the bass and
// leaves a centred sound's treble 1-2 dB lower; here the direct path is the exact complement instead.
//
// Changes ramp over kRampSeconds (the level and the pole move linearly; the low-pass keeps unity gain at DC throughout),
// so switching presets or turning it on / off never clicks. Stereo only: other channel counts pass untouched.
// Float-safe: the filter state is flushed below 1e-20 (no denormals in silence) and cleared if it ever goes non-finite.
//
// Threading: an instance belongs to one thread (the engine thread). The free functions are pure.
#include <complex>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace st::audio {

enum class CrossfeedPreset { Off, Light, Medium, Strong };

struct CrossfeedParams {
    double cutHz = 0;    // -3 dB corner of the cross path's low-pass
    double feedDb = 0;   // direct minus cross level in the bass (bs2b's "feed level"); lower = more crossfeed
};
// Light: Jan Meier's (650 Hz, 9.5 dB, the smallest change); Medium: Chu Moy's (700 Hz, 6 dB); Strong: bs2b's default
// (700 Hz, 4.5 dB, closest to loudspeakers at ±30°). Off: {0, 0}.
CrossfeedParams crossfeedParams(CrossfeedPreset p);

// Settings ids: "off" | "light" | "medium" | "strong" (anything else = Off).
const char* crossfeedId(CrossfeedPreset p);
CrossfeedPreset crossfeedFromId(std::string_view id);

// The cross path's level in the bass for a feed level: feedDb = 20·log10((1 - g) / g).
double crossfeedLevel(double feedDb);
// The filter as built at `sampleRate`, evaluated analytically at `freqHz`: the cross path X (what a hard-left signal
// puts into the right channel) and the direct path 1 - X (what stays on the left). Off: 0 and 1.
std::complex<double> crossfeedCross(CrossfeedPreset p, double freqHz, double sampleRate);
std::complex<double> crossfeedDirect(CrossfeedPreset p, double freqHz, double sampleRate);
// The cross path's group delay at `freqHz` in seconds (0 when off).
double crossfeedDelay(CrossfeedPreset p, double freqHz, double sampleRate);

class Crossfeed {
public:
    static constexpr double kRampSeconds = 0.020;

    // The output format; the filter state is cleared and a running ramp ends when it changes (the device reopened).
    void configure(uint32_t sampleRate, uint32_t channels);
    // From the next frame on, ramps to this preset over kRampSeconds (a new call mid-ramp ramps on from where it is).
    void setPreset(CrossfeedPreset p);
    CrossfeedPreset preset() const { return preset_; }
    // Clears the filter state and ends a ramp at its target (the output restarts from silence).
    void reset();
    // Something to do: a preset on, or a ramp to off still running (stereo formats only).
    bool active() const { return channels_ == 2 && (level_ != 0 || rampLeft_ > 0); }
    void process(float* interleaved, size_t frames);   // in place; no-op unless active()

private:
    void targets(double& level, double& pole) const;

    uint32_t rate_ = 0, channels_ = 0;
    CrossfeedPreset preset_ = CrossfeedPreset::Off;
    double level_ = 0, levelTarget_ = 0, levelStep_ = 0;   // g, the cross path's level
    double pole_ = 0, poleTarget_ = 0, poleStep_ = 0;      // the low-pass's pole (b0 = (1 - pole) / 2: unity at DC)
    uint32_t rampLeft_ = 0;                                 // frames
    double lp_ = 0, prev_ = 0;                              // the low-pass's output and its last input (R - L)
};

} // namespace st::audio
