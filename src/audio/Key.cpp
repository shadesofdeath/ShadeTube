#include "audio/Key.h"

#include "audio/KeyNotation.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>

namespace st::audio::key {

namespace {

constexpr double kLoHz = 50, kHiHz = 3500;
constexpr double kBassHz = 250;
constexpr int kMaxPeaks = 60;
constexpr int kHarmonics = 4;
constexpr double kHarmonicSlope = 0.6;
constexpr double kWindowHalf = 2.0 / 3.0;   // the cos² window's half width, semitones
constexpr double kBassBonus = 0.08;

// Key profiles by scale degree (tonic first). Temperley 1999 (as Essentia's "temperley") and Faraldo's EDMA (2016,
// Essentia's "edma").
constexpr double kTemperleyMajor[12] = {5.0, 2.0, 3.5, 2.0, 4.5, 4.0, 2.0, 4.5, 2.0, 3.5, 1.5, 4.0};
constexpr double kTemperleyMinor[12] = {5.0, 2.0, 3.5, 4.5, 2.0, 4.0, 2.0, 4.5, 3.5, 2.0, 1.5, 4.0};
constexpr double kEdmaMajor[12] = {1.00, 0.29, 0.50, 0.40, 0.60, 0.56, 0.32, 0.80, 0.31, 0.45, 0.42, 0.39};
constexpr double kEdmaMinor[12] = {1.00, 0.31, 0.44, 0.58, 0.33, 0.49, 0.29, 0.78, 0.43, 0.29, 0.53, 0.32};

size_t pow2AtLeast(size_t n) {
    size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

// In-place iterative radix-2 complex FFT with cached twiddles and bit reversal (as audio/Tempo's).
class Fft {
public:
    explicit Fft(size_t n) : n_(n), cos_(n / 2), sin_(n / 2), rev_(n) {
        for (size_t i = 0; i < n / 2; ++i) {
            const double a = -2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(n);
            cos_[i] = static_cast<float>(std::cos(a));
            sin_[i] = static_cast<float>(std::sin(a));
        }
        size_t bits = 0;
        while ((size_t{1} << bits) < n) ++bits;
        for (size_t i = 0; i < n; ++i) {
            size_t r = 0;
            for (size_t b = 0; b < bits; ++b)
                if (i & (size_t{1} << b)) r |= size_t{1} << (bits - 1 - b);
            rev_[i] = r;
        }
    }
    void run(float* re, float* im) const {
        for (size_t i = 0; i < n_; ++i)
            if (rev_[i] > i) {
                std::swap(re[i], re[rev_[i]]);
                std::swap(im[i], im[rev_[i]]);
            }
        for (size_t len = 2; len <= n_; len <<= 1) {
            const size_t half = len / 2, step = n_ / len;
            for (size_t i = 0; i < n_; i += len)
                for (size_t j = 0; j < half; ++j) {
                    const float wr = cos_[j * step], wi = sin_[j * step];
                    float* ar = re + i + j;
                    float* ai = im + i + j;
                    float* br = re + i + j + half;
                    float* bi = im + i + j + half;
                    const float tr = *br * wr - *bi * wi, ti = *br * wi + *bi * wr;
                    *br = *ar - tr;
                    *bi = *ai - ti;
                    *ar += tr;
                    *ai += ti;
                }
        }
    }

private:
    size_t n_;
    std::vector<float> cos_, sin_;
    std::vector<size_t> rev_;
};

std::vector<float> hann(size_t n) {
    std::vector<float> w(n);
    for (size_t i = 0; i < n; ++i)
        w[i] = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(n)));
    return w;
}

struct Peak {
    uint32_t frame;
    float midi;   // fractional MIDI note number (A4 = 69), before the tuning correction
    float mag;    // linear amplitude
};

// Pearson correlation of the chroma with a profile rotated to `tonic`.
double correlate(const double* chroma, const double* profile, int tonic) {
    double mc = 0, mp = 0;
    for (int i = 0; i < 12; ++i) {
        mc += chroma[i];
        mp += profile[i];
    }
    mc /= 12;
    mp /= 12;
    double num = 0, dc = 0, dp = 0;
    for (int pc = 0; pc < 12; ++pc) {
        const double a = chroma[pc] - mc;
        const double b = profile[(pc - tonic + 12) % 12] - mp;
        num += a * b;
        dc += a * a;
        dp += b * b;
    }
    return dc > 0 && dp > 0 ? num / std::sqrt(dc * dp) : 0;
}

// Adds weight w at fractional pitch class c (0..12) to 12 bins with the cos² window.
void spread(double* bins, double c, double w) {
    c = std::fmod(c, 12.0);
    if (c < 0) c += 12;
    const int base = static_cast<int>(std::floor(c));
    for (int j = base - 1; j <= base + 2; ++j) {
        const double d = std::abs(c - static_cast<double>(j));
        if (d >= kWindowHalf) continue;
        const double v = std::cos(std::numbers::pi * 0.5 * d / kWindowHalf);
        bins[((j % 12) + 12) % 12] += w * v * v;
    }
}

} // namespace

Estimate estimateKey(const float* x, size_t frames, uint32_t rate) {
    Estimate out;
    if (!x || rate < 8000 || frames < static_cast<size_t>(rate) * 4) return out;
    const size_t n = pow2AtLeast(static_cast<size_t>(rate * 0.7));
    const size_t hop = n / 2;
    const size_t count = (frames - n) / hop + 1;
    const auto window = hann(n);
    const Fft fft(n);
    const size_t kLo = std::max<size_t>(2, static_cast<size_t>(std::floor(kLoHz * n / rate)));
    const size_t kHi = std::min<size_t>(n / 2 - 2, static_cast<size_t>(std::ceil(kHiHz * n / rate)));
    std::vector<float> re(n), im(n), mag(n / 2 + 1);
    std::vector<Peak> peaks;
    peaks.reserve(count * kMaxPeaks);
    std::vector<float> frameMax(count, 0.f);
    std::vector<std::pair<float, size_t>> cand;
    for (size_t f = 0; f < count; ++f) {
        const float* s = x + f * hop;
        for (size_t i = 0; i < n; ++i) {
            re[i] = s[i] * window[i];
            im[i] = 0;
        }
        fft.run(re.data(), im.data());
        float top = 0;
        for (size_t k = kLo - 1; k <= kHi + 1; ++k) {
            mag[k] = std::sqrt(re[k] * re[k] + im[k] * im[k]);
            if (k >= kLo && k <= kHi) top = std::max(top, mag[k]);
        }
        frameMax[f] = top;
        if (top <= 1e-7f) continue;
        const float thr = top * 1e-3f;   // 60 dB under the frame's loudest
        cand.clear();
        for (size_t k = kLo; k <= kHi; ++k)
            if (mag[k] > thr && mag[k] >= mag[k - 1] && mag[k] > mag[k + 1]) cand.emplace_back(mag[k], k);
        if (cand.size() > kMaxPeaks) {
            std::partial_sort(cand.begin(), cand.begin() + kMaxPeaks, cand.end(),
                              [](const auto& a, const auto& b) { return a.first > b.first; });
            cand.resize(kMaxPeaks);
        }
        for (const auto& [m, k] : cand) {
            const double a = 20 * std::log10(std::max(mag[k - 1], 1e-12f)), b = 20 * std::log10(std::max(mag[k], 1e-12f)),
                         c = 20 * std::log10(std::max(mag[k + 1], 1e-12f));
            const double den = a - 2 * b + c;
            const double p = std::abs(den) > 1e-12 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
            const double hz = (static_cast<double>(k) + p) * rate / static_cast<double>(n);
            const double db = b - 0.25 * (a - c) * p;
            if (hz <= 0) continue;
            peaks.push_back({static_cast<uint32_t>(f), static_cast<float>(69 + 12 * std::log2(hz / 440.0)),
                             static_cast<float>(std::pow(10.0, db / 20))});
        }
    }
    // Frames far quieter than the excerpt's loudest are left out (fades, breaks).
    const float loudest = frameMax.empty() ? 0.f : *std::max_element(frameMax.begin(), frameMax.end());
    if (loudest <= 1e-7f || peaks.empty()) return out;

    // Tuning: the circular mean of the peaks' deviation from the equal-tempered grid.
    double sc = 0, ss = 0;
    for (const auto& pk : peaks) {
        if (frameMax[pk.frame] < loudest * 0.01f) continue;
        const double dev = pk.midi - std::round(pk.midi);
        const double w = std::sqrt(pk.mag);
        sc += w * std::cos(2 * std::numbers::pi * dev);
        ss += w * std::sin(2 * std::numbers::pi * dev);
    }
    const double tuning = (sc != 0 || ss != 0) ? std::atan2(ss, sc) / (2 * std::numbers::pi) : 0.0;   // semitones
    out.tuningCents = tuning * 100;

    double chroma[12] = {}, bass[12] = {};
    double frameC[12], frameB[12];
    size_t p = 0;
    for (size_t f = 0; f < count; ++f) {
        std::fill(std::begin(frameC), std::end(frameC), 0.0);
        std::fill(std::begin(frameB), std::end(frameB), 0.0);
        const bool use = frameMax[f] >= loudest * 0.01f;
        for (; p < peaks.size() && peaks[p].frame == f; ++p) {
            if (!use) continue;
            const auto& pk = peaks[p];
            const double midi = pk.midi - tuning;
            const double w0 = std::sqrt(pk.mag);
            for (int h = 1; h <= kHarmonics; ++h) {
                const double fundamental = midi - 12 * std::log2(static_cast<double>(h));
                if (440.0 * std::pow(2.0, (fundamental - 69) / 12) < 30) break;
                spread(frameC, fundamental, w0 * std::pow(kHarmonicSlope, h - 1));
            }
            if (440.0 * std::pow(2.0, (pk.midi - 69) / 12) < kBassHz) spread(frameB, midi, w0);
        }
        const double mc = *std::max_element(std::begin(frameC), std::end(frameC));
        if (mc > 0)
            for (int i = 0; i < 12; ++i) chroma[i] += frameC[i] / mc;
        const double mb = *std::max_element(std::begin(frameB), std::end(frameB));
        if (mb > 0)
            for (int i = 0; i < 12; ++i) bass[i] += frameB[i] / mb;
    }
    const double cmax = *std::max_element(std::begin(chroma), std::end(chroma));
    if (cmax <= 0) return out;
    out.chroma.assign(12, 0.0);
    double mean = 0;
    for (int i = 0; i < 12; ++i) {
        out.chroma[i] = chroma[i] / cmax;
        mean += out.chroma[i];
    }
    mean /= 12;
    double var = 0;
    for (double v : out.chroma) var += (v - mean) * (v - mean);
    out.contrast = mean > 0 ? std::sqrt(var / 12) / mean : 0;
    const double bmax = *std::max_element(std::begin(bass), std::end(bass));
    double bmean = 0;
    for (double v : bass) bmean += v;
    bmean /= 12;

    out.scores.assign(kCount, 0.0);
    int best = -1, second = -1;
    for (int k = 0; k < kCount; ++k) {
        const bool minor = k >= 12;
        const int t = k % 12;
        const double r = 0.5 * (correlate(out.chroma.data(), minor ? kTemperleyMinor : kTemperleyMajor, t) +
                                correlate(out.chroma.data(), minor ? kEdmaMinor : kEdmaMajor, t));
        const double bonus = bmax > 0 ? kBassBonus * (bass[t] - bmean) / bmax : 0.0;
        out.scores[static_cast<size_t>(k)] = r + bonus;
        if (best < 0 || out.scores[static_cast<size_t>(k)] > out.scores[static_cast<size_t>(best)]) {
            second = best;
            best = k;
        } else if (second < 0 || out.scores[static_cast<size_t>(k)] > out.scores[static_cast<size_t>(second)]) {
            second = k;
        }
    }
    const double s1 = out.scores[static_cast<size_t>(best)], s2 = second >= 0 ? out.scores[static_cast<size_t>(second)] : 0;
    out.confidence = std::clamp(s1, 0.0, 1.0);
    out.margin = s1 > 0 ? std::clamp((s1 - s2) / s1, 0.0, 1.0) : 0;
    if (std::getenv("SHADETUBE_KEY_DEBUG")) {
        std::fprintf(stderr, "  key: best %d (%.3f) second %d (%.3f) contrast %.3f tuning %+.1f c\n   chroma", best, s1, second, s2,
                     out.contrast, out.tuningCents);
        for (double v : out.chroma) std::fprintf(stderr, " %.2f", v);
        std::fprintf(stderr, "\n   bass  ");
        for (double v : bass) std::fprintf(stderr, " %.2f", bmax > 0 ? v / bmax : 0.0);
        std::fprintf(stderr, "\n");
    }
    if (out.contrast < kMinContrast || s1 < kMinCorrelation) return out;
    out.key = best;
    return out;
}

double estimateEnergy(const float* x, size_t frames, uint32_t rate, double* loudnessDb, double* centroidHz, double* onsetDensity) {
    if (!x || rate < 8000 || frames < static_cast<size_t>(rate) * 2) return -1;
    double sum2 = 0;
    for (size_t i = 0; i < frames; ++i) sum2 += static_cast<double>(x[i]) * x[i];
    const double rms = std::sqrt(sum2 / static_cast<double>(frames));
    const double db = rms > 1e-9 ? 20 * std::log10(rms) : -120;
    // 46 ms frames, hop 23 ms: the centroid and the spectral flux (log-compressed magnitudes, normalized level).
    const size_t n = pow2AtLeast(static_cast<size_t>(rate * 0.046));
    const size_t hop = n / 2;
    const size_t count = (frames - n) / hop + 1;
    const auto window = hann(n);
    const Fft fft(n);
    const float gain = rms > 1e-9 ? static_cast<float>(0.1 / rms) : 0.f;
    std::vector<float> re(n), im(n), prev(n / 2, 0.f), cur(n / 2, 0.f);
    double centroidSum = 0, centroidW = 0, fluxSum = 0;
    const size_t bins = std::min(n / 2, static_cast<size_t>(5000.0 * n / rate));
    for (size_t f = 0; f < count; ++f) {
        const float* s = x + f * hop;
        double e = 0;
        for (size_t i = 0; i < n; ++i) {
            re[i] = s[i] * window[i] * gain;
            im[i] = 0;
            e += static_cast<double>(s[i]) * s[i];
        }
        fft.run(re.data(), im.data());
        double num = 0, den = 0, flux = 0;
        for (size_t k = 1; k < bins; ++k) {
            const float m = std::sqrt(re[k] * re[k] + im[k] * im[k]);
            const double hz = static_cast<double>(k) * rate / static_cast<double>(n);
            num += hz * m;
            den += m;
            cur[k] = std::log1p(10.f * m);
            if (f > 0) flux += std::max(0.f, cur[k] - prev[k]);
        }
        if (den > 0) {
            centroidSum += (num / den) * e;
            centroidW += e;
        }
        fluxSum += flux / static_cast<double>(bins);
        std::swap(prev, cur);
    }
    const double centroid = centroidW > 0 ? centroidSum / centroidW : 0;
    const double onset = count > 1 ? fluxSum / static_cast<double>(count - 1) : 0;
    if (loudnessDb) *loudnessDb = db;
    if (centroidHz) *centroidHz = centroid;
    if (onsetDensity) *onsetDensity = onset;
    const double l = std::clamp((db + 30) / 20, 0.0, 1.0);
    const double c = std::clamp((centroid - 400) / 1800, 0.0, 1.0);
    const double o = std::clamp(onset / 0.12, 0.0, 1.0);
    return std::clamp(0.45 * l + 0.25 * c + 0.30 * o, 0.0, 1.0);
}

Analysis analyze(const float* mono, size_t frames, uint32_t rate) {
    Analysis a;
    a.key = estimateKey(mono, frames, rate);
    a.energy = estimateEnergy(mono, frames, rate, &a.loudnessDb, &a.centroidHz, &a.onsetDensity);
    return a;
}

} // namespace st::audio::key
