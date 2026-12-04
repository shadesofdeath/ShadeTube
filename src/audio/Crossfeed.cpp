#include "audio/Crossfeed.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace st::audio {

namespace {

// The low-pass's pole for a corner at `sampleRate`: the bilinear transform of 1 / (1 + s/ωc), prewarped so the -3 dB
// point stays at cutHz whatever the rate. H(z) = (1 - a) / 2 · (1 + z⁻¹) / (1 - a·z⁻¹): unity at DC, zero at Nyquist.
double poleFor(double cutHz, double sampleRate) {
    if (sampleRate <= 0) return 0;
    const double fc = std::clamp(cutHz, 20.0, 0.45 * sampleRate);
    const double k = std::tan(std::numbers::pi * fc / sampleRate);
    return (1 - k) / (1 + k);
}

} // namespace

CrossfeedParams crossfeedParams(CrossfeedPreset p) {
    switch (p) {
    case CrossfeedPreset::Light: return {650, 9.5};    // bs2b "jmeier": the smallest change, for relaxed listening
    case CrossfeedPreset::Medium: return {700, 6.0};   // bs2b "cmoy": Chu Moy's analog crossfeed
    case CrossfeedPreset::Strong: return {700, 4.5};   // bs2b's default: loudspeakers at ±30°, about 3 m away
    case CrossfeedPreset::Off: break;
    }
    return {};
}

const char* crossfeedId(CrossfeedPreset p) {
    switch (p) {
    case CrossfeedPreset::Light: return "light";
    case CrossfeedPreset::Medium: return "medium";
    case CrossfeedPreset::Strong: return "strong";
    case CrossfeedPreset::Off: break;
    }
    return "off";
}

CrossfeedPreset crossfeedFromId(std::string_view id) {
    if (id == "light") return CrossfeedPreset::Light;
    if (id == "medium") return CrossfeedPreset::Medium;
    if (id == "strong") return CrossfeedPreset::Strong;
    return CrossfeedPreset::Off;
}

double crossfeedLevel(double feedDb) { return 1.0 / (1.0 + std::pow(10.0, feedDb / 20.0)); }

std::complex<double> crossfeedCross(CrossfeedPreset p, double freqHz, double sampleRate) {
    if (p == CrossfeedPreset::Off || sampleRate <= 0) return 0.0;
    const CrossfeedParams c = crossfeedParams(p);
    const double g = crossfeedLevel(c.feedDb), a = poleFor(c.cutHz, sampleRate);
    const std::complex<double> zi = std::polar(1.0, -2 * std::numbers::pi * freqHz / sampleRate);   // z⁻¹
    return g * (1 - a) / 2 * (1.0 + zi) / (1.0 - a * zi);
}

std::complex<double> crossfeedDirect(CrossfeedPreset p, double freqHz, double sampleRate) {
    return 1.0 - crossfeedCross(p, freqHz, sampleRate);
}

double crossfeedDelay(CrossfeedPreset p, double freqHz, double sampleRate) {
    if (p == CrossfeedPreset::Off || sampleRate <= 0) return 0;
    const double a = poleFor(crossfeedParams(p).cutHz, sampleRate);
    const double c = std::cos(2 * std::numbers::pi * freqHz / sampleRate);
    // (1 + z⁻¹) delays by half a sample at every frequency; the pole adds (a·cos ω - a²) / (1 - 2a·cos ω + a²).
    const double samples = 0.5 + (a * c - a * a) / (1 - 2 * a * c + a * a);
    return samples / sampleRate;
}

void Crossfeed::targets(double& level, double& pole) const {
    if (preset_ == CrossfeedPreset::Off) {   // the level goes to 0; the corner stays where it is
        level = 0;
        pole = pole_;
        return;
    }
    const CrossfeedParams c = crossfeedParams(preset_);
    level = crossfeedLevel(c.feedDb);
    pole = poleFor(c.cutHz, rate_);
}

void Crossfeed::configure(uint32_t sampleRate, uint32_t channels) {
    if (sampleRate == rate_ && channels == channels_) return;
    rate_ = sampleRate;
    channels_ = channels;
    targets(levelTarget_, poleTarget_);
    reset();
}

void Crossfeed::setPreset(CrossfeedPreset p) {
    if (p == preset_) return;
    preset_ = p;
    if (rate_ == 0) return;   // configure() sets it up
    targets(levelTarget_, poleTarget_);
    if (level_ == 0 && rampLeft_ == 0) {   // the cross path is silent: its corner may jump, its state is clear
        pole_ = poleTarget_;
        lp_ = prev_ = 0;
    }
    rampLeft_ = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(kRampSeconds * rate_)));
    levelStep_ = (levelTarget_ - level_) / rampLeft_;
    poleStep_ = (poleTarget_ - pole_) / rampLeft_;
}

void Crossfeed::reset() {
    lp_ = prev_ = 0;
    level_ = levelTarget_;
    pole_ = poleTarget_;
    levelStep_ = poleStep_ = 0;
    rampLeft_ = 0;
}

void Crossfeed::process(float* x, size_t frames) {
    if (!active() || frames == 0) return;
    double level = level_, pole = pole_, lp = lp_, prev = prev_;
    uint32_t left = rampLeft_;
    for (size_t i = 0; i < frames; ++i, x += 2) {
        if (left > 0) {
            if (--left == 0) {   // the last frame of the ramp lands exactly on the target
                level = levelTarget_;
                pole = poleTarget_;
            } else {
                level += levelStep_;
                pole += poleStep_;
            }
        }
        const double l = x[0], r = x[1];
        const double d = r - l;   // what the two channels don't share; a centred sound has none
        lp = 0.5 * (1 - pole) * (d + prev) + pole * lp;
        if (std::fabs(lp) < 1e-15) lp = 0;   // -300 dB: no denormals in silence (nor tiny floats out of l + y)
        prev = d;
        const double y = level * lp;   // X·(R - L)
        x[0] = static_cast<float>(l + y);
        x[1] = static_cast<float>(r - y);
    }
    if (!std::isfinite(lp) || !std::isfinite(prev)) lp = prev = 0;   // a NaN / Inf that came in doesn't stay
    level_ = level;
    pole_ = pole;
    rampLeft_ = left;
    if (level_ == 0 && rampLeft_ == 0) lp = prev = 0;   // off and settled: the next start is clean
    lp_ = lp;
    prev_ = prev;
}

} // namespace st::audio
