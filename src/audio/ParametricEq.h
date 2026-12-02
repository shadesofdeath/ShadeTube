#pragma once
// Parametric equalizer for headphone correction (internal to st_audio; the app's AutoEq profiles, Ayarlar › Ses).
//
// Filters: peaking, low-shelf and high-shelf biquads (plus low / high pass), all from the RBJ "Audio EQ Cookbook" with
// the Q AutoEq and Equalizer APO use, so a ParametricEQ.txt sounds as it does there. Up to kPeqMaxFilters, run in
// double precision on interleaved float PCM after the 10-band equalizer. Clipping-safe: the gain in front of the
// filters is the profile's preamp, lowered further when the combined response still rises above 0 dB anywhere in the
// audible range (peqGainDb); the output limiter catches what is left. Coefficients follow the output rate (exclusive
// mode changes it per track).
//
// parsePeqText reads AutoEq's "ParametricEQ.txt" and Equalizer APO configuration files ("Preamp: -6.3 dB",
// "Filter 1: ON PK Fc 105 Hz Gain 6.5 dB Q 0.70").
//
// Threading: a ParametricEq instance belongs to one thread (the engine thread). The free functions are pure.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::audio {

inline constexpr size_t kPeqMaxFilters = 20;
inline constexpr float kPeqMaxGainDb = 30.f;   // per filter and preamp, +/-

enum class PeqType { Peaking, LowShelf, HighShelf, LowPass, HighPass };

struct PeqFilter {
    PeqType type = PeqType::Peaking;
    float freqHz = 1000;
    float gainDb = 0;       // ignored by low / high pass
    float q = 0.7071f;
    bool operator==(const PeqFilter&) const = default;
};

struct PeqProfile {
    bool enabled = false;
    float preampDb = 0;
    std::vector<PeqFilter> filters;
    bool active() const { return enabled && !filters.empty(); }
    bool operator==(const PeqProfile&) const = default;
};

// Normalised biquad (a0 = 1).
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
};
Biquad peqCoefficients(const PeqFilter& f, double sampleRate);
// Magnitude response in dB at `freqHz`: one filter, and all of a profile's filters (the preamp not included).
double peqFilterResponseDb(const PeqFilter& f, double freqHz, double sampleRate = 48000);
double peqResponseDb(const PeqProfile& p, double freqHz, double sampleRate = 48000);
// The largest value of peqResponseDb over 20 Hz .. 20 kHz (or Nyquist), at least 0.
double peqPeakDb(const PeqProfile& p, double sampleRate = 48000);
// The gain applied in front of the filters: the preamp, or lower when preamp + the peak of the response would still be
// above 0 dB (so a full-scale master never clips in the filters).
double peqGainDb(const PeqProfile& p, double sampleRate = 48000);

// Short type code as in the files ("PK", "LSC", "HSC", "LPQ", "HPQ").
const char* peqTypeCode(PeqType t);
std::optional<PeqType> peqTypeFromCode(std::string_view code);

// Reads a ParametricEQ.txt / Equalizer APO config. Lines it understands: "Preamp: <x> dB" (several add up), "Filter[ n]:
// ON|OFF <type> Fc <f> Hz [Gain <g> dB] [Q <q>]" with the types PK / PEQ / Modal (peaking), LS / LSC, HS / HSC (shelves,
// an optional slope like "LSC 12dB" is ignored), LP / LPQ, HP / HPQ; "#" comments. Filters after a "Channel:" line that
// does not name every channel, OFF filters, GraphicEQ lines and other types are skipped and counted. Nothing usable ->
// nullopt. The profile comes back enabled; frequencies, gains and Q are clamped to sane ranges, at most kPeqMaxFilters.
struct PeqParseInfo {
    int filters = 0;          // filters taken
    int skipped = 0;          // filter lines left out (off, per channel, unsupported, beyond the limit)
    bool graphicEq = false;   // a GraphicEQ line was there (not supported)
};
std::optional<PeqProfile> parsePeqText(std::string_view text, PeqParseInfo* info = nullptr);
// The profile as an Equalizer APO config (what parsePeqText reads back).
std::string formatPeqText(const PeqProfile& p);

class ParametricEq {
public:
    // Recomputes the coefficients; filter state is kept when the filters keep their number and types (a small edit), reset
    // otherwise or when the format changes.
    void configure(const PeqProfile& profile, uint32_t sampleRate, uint32_t channels);
    bool active() const { return active_; }
    void process(float* interleaved, size_t frames);   // in place; no-op when inactive
    void reset();

private:
    struct State {
        double z1 = 0, z2 = 0;   // transposed direct form II
    };
    std::vector<Biquad> coeffs_;
    std::vector<PeqType> types_;
    std::vector<State> state_;   // [filter * channels + channel]
    uint32_t rate_ = 0, channels_ = 0;
    float gain_ = 1.f;
    bool active_ = false;
};

} // namespace st::audio
