#include "audio/AutoMix.h"

#include "audio/Decoder.h"
#include "audio/ProgressiveBuffer.h"
#include "audio/Tempo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <numeric>

namespace st::audio::automix {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr float kSilence = 0.00316f;     // -50 dBFS peak: silence
constexpr size_t kN = 256;               // fine onset function: frame (23 ms) ...
constexpr size_t kHop = 16;              // ... every 1.45 ms
constexpr size_t kLag = 2;               // flux against the frame 2.9 ms earlier
constexpr int kBands = 12;               // log-spaced, 40 Hz .. 5 kHz
constexpr int kLowBands = 4;             // the ones under ~200 Hz (kick, bass)
constexpr double kLoHz = 40, kHiHz = 5000;
constexpr double kFr = static_cast<double>(kRate) / kHop;   // onset frames a second

// In-place radix-2 complex FFT (the analysis' small frames; audio/Fft is fixed at 2048 points).
class SmallFft {
public:
    explicit SmallFft(size_t n) : n_(n), cos_(n / 2), sin_(n / 2), rev_(n) {
        for (size_t i = 0; i < n / 2; ++i) {
            const double a = -2.0 * kPi * static_cast<double>(i) / static_cast<double>(n);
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

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    const size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(m), v.end());
    return v[m];
}

double percentile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    const size_t k = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

// Minus the moving average over +-half frames, rectified: what stands out of its surroundings.
void highPass(std::vector<float>& x, size_t half) {
    const size_t n = x.size();
    std::vector<double> prefix(n + 1, 0.0);
    for (size_t i = 0; i < n; ++i) prefix[i + 1] = prefix[i] + x[i];
    std::vector<float> out(n);
    for (size_t i = 0; i < n; ++i) {
        const size_t a = i > half ? i - half : 0, b = std::min(n, i + half + 1);
        const double mean = (prefix[b] - prefix[a]) / static_cast<double>(b - a);
        out[i] = static_cast<float>(std::max(0.0, x[i] - mean));
    }
    x.swap(out);
}

// The fine onset functions and band levels of a mono stretch.
struct Onsets {
    std::vector<float> all, low;     // flux of all bands / the low ones, high-passed (per onset frame)
    std::vector<float> mix;          // all + low, each over its mean: the beat function
    std::vector<float> levels;       // [frame * kBands + band]: log band levels
    size_t frames = 0;

    // Value at a fractional frame (linear).
    static float at(const std::vector<float>& f, double k) {
        if (k < 0 || k >= static_cast<double>(f.size() - 1)) return 0.f;
        const size_t i = static_cast<size_t>(k);
        const float t = static_cast<float>(k - static_cast<double>(i));
        return f[i] * (1 - t) + f[i + 1] * t;
    }
    // The maximum of `f` within [c - r, c + r] and where it is (parabolic interpolation).
    static float peak(const std::vector<float>& f, double c, double r, double* where = nullptr) {
        const long lo = std::max<long>(1, static_cast<long>(std::floor(c - r)));
        const long hi = std::min<long>(static_cast<long>(f.size()) - 2, static_cast<long>(std::ceil(c + r)));
        if (lo > hi) {
            if (where) *where = c;
            return 0.f;
        }
        long best = lo;
        for (long i = lo; i <= hi; ++i)
            if (f[static_cast<size_t>(i)] > f[static_cast<size_t>(best)]) best = i;
        const double y0 = f[static_cast<size_t>(best - 1)], y1 = f[static_cast<size_t>(best)], y2 = f[static_cast<size_t>(best + 1)];
        const double den = y0 - 2 * y1 + y2;
        const double d = std::abs(den) > 1e-12 ? std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5) : 0.0;
        if (where) *where = static_cast<double>(best) + d;
        return static_cast<float>(y1);
    }
};

Onsets onsets(const float* x, size_t n) {
    Onsets o;
    if (n < kN + kHop * (kLag + 1)) return o;
    const size_t count = (n - kN) / kHop + 1;
    o.frames = count;
    double sum2 = 0;
    for (size_t i = 0; i < n; ++i) sum2 += static_cast<double>(x[i]) * x[i];
    const double rms = std::sqrt(sum2 / static_cast<double>(n));
    const float gain = rms > 1e-7 ? static_cast<float>(0.1 / rms) : 0.f;
    std::vector<float> window(kN);
    for (size_t i = 0; i < kN; ++i) window[i] = static_cast<float>(0.5 - 0.5 * std::cos(2 * kPi * static_cast<double>(i) / kN));
    std::vector<size_t> edge(kBands + 1);
    for (int b = 0; b <= kBands; ++b) {
        const double f = kLoHz * std::pow(kHiHz / kLoHz, static_cast<double>(b) / kBands);
        edge[b] = std::clamp<size_t>(static_cast<size_t>(std::lround(f * kN / kRate)), 1, kN / 2);
        if (b > 0 && edge[b] <= edge[b - 1]) edge[b] = std::min(kN / 2, edge[b - 1] + 1);
    }
    const SmallFft fft(kN);
    std::vector<float> re(kN), im(kN);
    o.levels.assign(count * kBands, 0.f);
    for (size_t f = 0; f < count; ++f) {
        const float* s = x + f * kHop;
        for (size_t i = 0; i < kN; ++i) {
            re[i] = s[i] * window[i] * gain;
            im[i] = 0;
        }
        fft.run(re.data(), im.data());
        for (int b = 0; b < kBands; ++b) {
            float e = 0;
            for (size_t k = edge[b]; k < edge[b + 1]; ++k) e += re[k] * re[k] + im[k] * im[k];
            o.levels[f * kBands + b] = std::log1p(100.f * std::sqrt(e / static_cast<float>(edge[b + 1] - edge[b])));
        }
    }
    o.all.assign(count, 0.f);
    o.low.assign(count, 0.f);
    for (size_t f = kLag; f < count; ++f) {
        float a = 0, l = 0;
        for (int b = 0; b < kBands; ++b) {
            const float d = std::max(0.f, o.levels[f * kBands + b] - o.levels[(f - kLag) * kBands + b]);
            a += d;
            if (b < kLowBands) l += d;
        }
        o.all[f] = a;
        o.low[f] = l;
    }
    const size_t half = static_cast<size_t>(kFr * 0.25);
    highPass(o.all, half);
    highPass(o.low, half);
    auto mean = [](const std::vector<float>& v) {
        double s = 0;
        for (float x : v) s += x;
        return v.empty() ? 0.0 : s / static_cast<double>(v.size());
    };
    const double ma = mean(o.all), ml = mean(o.low);
    o.mix.assign(count, 0.f);
    for (size_t f = 0; f < count; ++f)
        o.mix[f] = static_cast<float>((ma > 1e-9 ? o.all[f] / ma : 0.0) + 1.5 * (ml > 1e-9 ? o.low[f] / ml : 0.0));
    // A light smoothing (+-2 frames, triangular): a beat's peak doesn't split over two frames.
    std::vector<float> sm(count, 0.f);
    for (size_t i = 0; i < count; ++i) {
        float s = 0, w = 0;
        for (int k = -2; k <= 2; ++k) {
            const long j = static_cast<long>(i) + k;
            if (j < 0 || j >= static_cast<long>(count)) continue;
            const float wk = static_cast<float>(3 - std::abs(k));
            s += wk * o.mix[static_cast<size_t>(j)];
            w += wk;
        }
        sm[i] = s / w;
    }
    o.mix.swap(sm);
    return o;
}

// Weighted least squares t = a + b k.
bool fitLine(const std::vector<double>& k, const std::vector<double>& t, const std::vector<double>& w, double& a, double& b) {
    double sw = 0, sk = 0, st = 0, skk = 0, skt = 0;
    for (size_t i = 0; i < k.size(); ++i) {
        sw += w[i];
        sk += w[i] * k[i];
        st += w[i] * t[i];
        skk += w[i] * k[i] * k[i];
        skt += w[i] * k[i] * t[i];
    }
    const double den = sw * skk - sk * sk;
    if (sw <= 0 || std::abs(den) < 1e-12) return false;
    b = (sw * skt - sk * st) / den;
    a = (st - b * sk) / sw;
    return true;
}

} // namespace

// ---- analysis -----------------------------------------------------------------------------------------------------

Grid analyze(const float* x, size_t n, double start, Span span) {
    Grid g;
    g.from = start;
    g.to = start + static_cast<double>(n) / kRate;
    g.soundFrom = g.to;
    g.soundTo = g.from;
    const size_t blk = kRate / 100;
    for (size_t b = 0; b * blk < n; ++b) {
        float pk = 0;
        for (size_t i = b * blk; i < std::min(n, (b + 1) * blk); ++i) pk = std::max(pk, std::fabs(x[i]));
        if (pk < kSilence) continue;
        if (g.soundFrom >= g.to) g.soundFrom = start + static_cast<double>(b * blk) / kRate;
        g.soundTo = start + static_cast<double>(std::min(n, (b + 1) * blk)) / kRate;
    }
    if (g.soundTo - g.soundFrom < 6) return g;

    const tempo::Estimate est = tempo::estimate(x, n, kRate);
    g.confidence = est.confidence;
    if (est.bpm <= 0) return g;
    const Onsets o = onsets(x, n);
    if (o.frames < 16) return g;
    const std::vector<float>& f = o.mix;
    const double count = static_cast<double>(o.frames);

    // Period and phase: the grid (within +-0.5 % of the estimate) whose points collect the most onset strength.
    const double p0 = 60.0 / est.bpm * kFr;
    double bestP = p0, bestPhase = 0, bestScore = -1;
    for (int s = -10; s <= 10; ++s) {
        const double p = p0 * (1 + 0.0005 * s);
        for (double ph = 0; ph < p; ph += 1.0) {
            double score = 0;
            for (double c = ph; c < count; c += p) score += Onsets::at(f, c);
            if (score > bestScore) {
                bestScore = score;
                bestP = p;
                bestPhase = ph;
            }
        }
    }
    const double first0 = bestPhase;   // the grid's beat 0 (onset frames)
    const int beats = static_cast<int>((count - 1 - first0) / bestP) + 1;
    if (beats < 16) return g;

    // Each beat: the peak near its grid point, the strongest nearby off the beat (eighths / sixteenths), whether it hits.
    struct Beat {
        double where = 0;   // the peak (onset frames)
        float on = 0, off = 0, low = 0;
    };
    std::vector<Beat> bt(static_cast<size_t>(beats));
    auto measure = [&](double phase, double period) {
        const double r = 0.07 * period;
        for (int j = 0; j < beats; ++j) {
            const double c = phase + j * period;
            Beat& b = bt[static_cast<size_t>(j)];
            b.on = Onsets::peak(f, c, r, &b.where);
            b.off = std::max({Onsets::peak(f, c + 0.25 * period, r), Onsets::peak(f, c + 0.5 * period, r),
                              Onsets::peak(f, c + 0.75 * period, r)});
            b.low = Onsets::peak(o.low, c, r);
        }
    };
    measure(first0, bestP);
    // Refine phase and period: the beats' peaks fitted to a line (weighted by strength), twice without the outliers.
    double phase = first0, period = bestP;
    {
        std::vector<double> ks, ts, ws;
        double limit = 0.06 * period;
        const double strong = percentile([&] {
            std::vector<double> v;
            for (const Beat& b : bt) v.push_back(b.on);
            return v;
        }(), 0.75);
        for (int pass = 0; pass < 3; ++pass) {
            ks.clear();
            ts.clear();
            ws.clear();
            for (int j = 0; j < beats; ++j) {
                const Beat& b = bt[static_cast<size_t>(j)];
                if (b.on < 0.3 * strong || b.on < 1.2f * b.off) continue;
                const double res = b.where - (phase + j * period);
                if (pass > 0 && std::abs(res) > limit) continue;
                ks.push_back(j);
                ts.push_back(b.where);
                ws.push_back(b.on);
            }
            double a = 0, s = 0;
            if (ks.size() < 8 || !fitLine(ks, ts, ws, a, s) || std::abs(s / bestP - 1) > 0.01) break;
            phase = a;
            period = s;
            limit = std::max(0.004 * kFr, 0.03 * period);
        }
    }
    measure(phase, period);

    // The steady span: beats whose peak stands out (of the song's typical beat and of what lies between beats), over
    // eight beats at a time.
    std::vector<double> ons;
    for (const Beat& b : bt) ons.push_back(b.on);
    const double typical = percentile(ons, 0.75);
    std::vector<char> hit(static_cast<size_t>(beats), 0);
    for (int j = 0; j < beats; ++j) {
        const Beat& b = bt[static_cast<size_t>(j)];
        hit[static_cast<size_t>(j)] = typical > 1e-6 && b.on >= 0.3 * typical && b.on >= 1.15f * b.off;
    }
    std::vector<char> steady(static_cast<size_t>(beats), 0);
    for (int j = 0; j < beats; ++j) {
        int hits = 0, total = 0;
        double on = 0, off = 0;
        for (int k = std::max(0, j - 4); k < std::min(beats, j + 4); ++k) {
            hits += hit[static_cast<size_t>(k)];
            on += bt[static_cast<size_t>(k)].on;
            off += bt[static_cast<size_t>(k)].off;
            ++total;
        }
        steady[static_cast<size_t>(j)] = total > 0 && hits >= 0.7 * total && on >= 1.3 * off;
    }
    // The runs of steady beats (at least four bars): the span is the longest, the first or the last.
    int runFrom = -1, runTo = -1;
    for (int j = 0; j < beats;) {
        if (!steady[static_cast<size_t>(j)]) {
            ++j;
            continue;
        }
        int k = j;
        while (k < beats && steady[static_cast<size_t>(k)]) ++k;
        const bool take = k - j >= 16 && (runFrom < 0 || span == Span::Last || (span == Span::Longest && k - j > runTo - runFrom));
        if (take) {
            runFrom = j;
            runTo = k;
            if (span == Span::First) break;
        }
        j = k;
    }
    if (runFrom < 0) return g;   // a tempo, but no steady beat (speech, a pad, rubato)
    // The windows blur the run's edges by up to half a window: extend it over the hits right next to it.
    while (runFrom > 0 && hit[static_cast<size_t>(runFrom - 1)]) --runFrom;
    while (runTo < beats && hit[static_cast<size_t>(runTo)]) ++runTo;

    // Phase and period once more, from the steady span's beats alone.
    {
        std::vector<double> ks, ts, ws;
        for (int j = runFrom; j < runTo; ++j) {
            const Beat& b = bt[static_cast<size_t>(j)];
            if (!hit[static_cast<size_t>(j)]) continue;
            if (std::abs(b.where - (phase + j * period)) > std::max(0.004 * kFr, 0.03 * period)) continue;
            ks.push_back(j);
            ts.push_back(b.where);
            ws.push_back(b.on);
        }
        double a = 0, s = 0;
        if (ks.size() >= 8 && fitLine(ks, ts, ws, a, s) && std::abs(s / period - 1) < 0.005) {
            phase = a;
            period = s;
        }
        double e2 = 0;
        g.beats.clear();
        for (size_t i = 0; i < ks.size(); ++i) {
            const double res = ts[i] - (phase + ks[i] * period);
            e2 += res * res;
            g.beats.push_back(start + ts[i] / kFr);
        }
        g.gridErrorMs = ks.empty() ? 0 : std::sqrt(e2 / static_cast<double>(ks.size())) / kFr * 1000;
    }
    // Onset frame k holds the flux of the window starting at sample k * kHop. An onset raises it most where the Hann
    // window's slope is steepest, three quarters into the window: that is the onset's time.
    auto timeOf = [&](double frame) { return start + (frame * kHop + 0.75 * kN) / kRate; };
    g.period = period / kFr;
    g.bpm = 60.0 / g.period;
    g.phase = timeOf(phase);
    g.steadyFrom = timeOf(phase + runFrom * period);
    g.steadyTo = timeOf(phase + runTo * period);

    // Downbeat: the beat of four with the hardest low band and the biggest change of sound (band levels of the beat
    // against the one before).
    auto bandsBetween = [&](double fa, double fb, float* v) {
        const size_t a = static_cast<size_t>(std::clamp(fa, 0.0, count - 1)), b = static_cast<size_t>(std::clamp(fb, 0.0, count));
        for (int k = 0; k < kBands; ++k) v[k] = 0;
        if (b <= a) return;
        for (size_t i = a; i < b; ++i)
            for (int k = 0; k < kBands; ++k) v[k] += o.levels[i * kBands + k];
        for (int k = 0; k < kBands; ++k) v[k] /= static_cast<float>(b - a);
    };
    std::vector<double> change(static_cast<size_t>(beats), 0.0);
    {
        float prev[kBands], cur[kBands];
        for (int j = runFrom; j < runTo; ++j) {
            bandsBetween(phase + (j - 1) * period, phase + j * period, prev);
            bandsBetween(phase + j * period, phase + (j + 1) * period, cur);
            double d = 0;
            for (int k = 0; k < kBands; ++k) d += (cur[k] - prev[k]) * (cur[k] - prev[k]);
            change[static_cast<size_t>(j)] = std::sqrt(d);
        }
    }
    double meanLow = 0, meanChange = 0;
    for (int j = runFrom; j < runTo; ++j) {
        meanLow += bt[static_cast<size_t>(j)].low;
        meanChange += change[static_cast<size_t>(j)];
    }
    meanLow /= runTo - runFrom;
    meanChange /= runTo - runFrom;
    double score[4] = {0, 0, 0, 0};
    for (int j = runFrom; j < runTo; ++j)
        score[j % 4] += (meanLow > 1e-9 ? bt[static_cast<size_t>(j)].low / meanLow : 0) +
                        (meanChange > 1e-9 ? change[static_cast<size_t>(j)] / meanChange : 0);
    g.downbeat = static_cast<int>(std::max_element(score, score + 4) - score);

    // Bars inside the steady span, their level and their change of sound.
    int j0 = runFrom;
    while (j0 % 4 != g.downbeat) ++j0;
    std::vector<std::array<float, kBands>> barBands;
    for (int j = j0; j + 4 <= runTo; j += 4) {
        const double fa = phase + j * period, fb = phase + (j + 4) * period;
        g.bars.push_back(timeOf(fa));
        const size_t sa = std::min(n, static_cast<size_t>(std::max(0.0, fa * kHop)));
        const size_t sb = std::min(n, static_cast<size_t>(std::max(0.0, fb * kHop)));
        double e = 0;
        for (size_t i = sa; i < sb; ++i) e += static_cast<double>(x[i]) * x[i];
        const double rms = sb > sa ? std::sqrt(e / static_cast<double>(sb - sa)) : 0;
        g.barDb.push_back(static_cast<float>(20 * std::log10(std::max(rms, 1e-6))));
        std::array<float, kBands> v{};
        bandsBetween(fa, fb, v.data());
        barBands.push_back(v);
    }
    const size_t bars = g.bars.size();
    g.barChange.assign(bars, 0.f);
    g.phrase.assign(bars, 0);
    // What enters at a bar's start: the band levels that rise against the bar before (a crash, a new part), plus a
    // level step. Sections of pop and dance music run in multiples of 8 bars, so when one of the 8 bar positions
    // collects clearly more of it than the others, every bar at that position starts a phrase; otherwise the bars
    // whose change stands out do.
    for (size_t i = 1; i < bars; ++i) {
        double d = 0;
        for (size_t k = 0; k < static_cast<size_t>(kBands); ++k) d += std::max(0.f, barBands[i][k] - barBands[i - 1][k]);
        g.barChange[i] = static_cast<float>(d + 0.05 * std::max(0.f, g.barDb[i] - g.barDb[i - 1]));
    }
    std::vector<double> ch;
    for (size_t i = 1; i < bars; ++i) ch.push_back(g.barChange[i]);
    const double med = median(ch);
    double cls[8] = {}, cnt[8] = {};
    for (size_t i = 1; i < bars; ++i) {
        cls[i % 8] += g.barChange[i];
        cnt[i % 8] += 1;
    }
    std::vector<double> means;
    for (int k = 0; k < 8; ++k)
        if (cnt[k] > 0) means.push_back(cls[k] / cnt[k]);
    int best = -1;
    if (bars >= 12 && means.size() == 8) {
        int b = 0;
        for (int k = 1; k < 8; ++k)
            if (cls[k] / cnt[k] > cls[b] / cnt[b]) b = k;
        if (cls[b] / cnt[b] >= 1.6 * median(means) && cls[b] / cnt[b] > 0.05) best = b;
    }
    for (size_t i = 1; i < bars; ++i) {
        const float c = g.barChange[i];
        const bool step = g.barDb[i] - g.barDb[i - 1] >= 3.f;
        if (best >= 0) g.phrase[i] = static_cast<int>(i % 8) == best || step;
        else g.phrase[i] = (c >= 2.0 * med && c > 0.05) || step;
    }
    if (best == 0) g.phrase[0] = 1;
    return g;
}

// ---- plan ---------------------------------------------------------------------------------------------------------

Plan plan(const Grid& a, double aDur, double earliest, const Grid& b, double bDur) {
    Plan p;
    auto fail = [&p](const char* why) {
        p.ok = false;
        p.reason = why;
        return p;
    };
    if (a.bpm <= 0 || a.bars.size() < 4) return fail("the outgoing song has no steady beat at its end");
    if (b.bpm <= 0 || b.bars.size() < 4) return fail("the incoming song has no steady beat at its start");
    p.outBpm = a.bpm;
    p.inBpm = b.bpm;
    // The incoming song's tempo factor: its beat (or its half / double) on the outgoing one's.
    double speed = 0;
    for (double m : {1.0, 0.5, 2.0}) {
        const double s = a.bpm * m / b.bpm;
        if (speed == 0 || std::abs(std::log(s)) < std::abs(std::log(speed))) speed = s;
    }
    if (std::abs(speed - 1) > kMaxStretch) return fail("the tempos are too far apart");
    // The same tempo (within the estimate's precision: under 4 ms of drift over the longest overlap) plays as it is,
    // without the stretcher's jitter.
    if (std::abs(speed - 1) < 0.00015) speed = 1;
    p.speed = speed;
    p.beat = a.period;
    const double bar = 4 * a.period;

    // The incoming song starts at its first downbeat of steady beat (past a silent, spoken or beatless intro).
    p.inAt = b.bars.front();
    if (p.inAt > kMaxInSkip) return fail("the incoming song's beat starts too late");
    // Its steady beat must carry the whole overlap (its time runs at `speed`); a short song isn't mostly overlap.
    const double bRoom = b.steadyTo - p.inAt + 0.25 * b.period;
    const double bLeft = bDur > 0 ? bDur - p.inAt : 1e9;

    // The outgoing song's music ends where its steady beat or its sound ends, or a bar into a fade-out (every bar from
    // there on more than 9 dB under the tail's typical level).
    double aEnd = std::min({a.steadyTo, a.soundTo, aDur > 0 ? aDur : 1e9});
    {
        std::vector<double> db(a.barDb.begin(), a.barDb.end());
        const double med = median(db);
        size_t fadeFrom = a.bars.size();
        while (fadeFrom > 0 && a.barDb[fadeFrom - 1] < med - 9) --fadeFrom;
        if (fadeFrom < a.bars.size() && fadeFrom > 0) aEnd = std::min(aEnd, a.bars[fadeFrom] + bar);
    }

    for (int n : {8, 16, 4}) {
        const double len = n * bar;
        if (len < kMinOverlap || len > kMaxOverlap) continue;
        if (len * speed > bRoom || len * speed > 0.5 * bLeft) continue;
        if (aDur > 0 && len > 0.5 * aDur) continue;
        // The latest phrase-start downbeat whose overlap ends by the music's end; the latest downbeat when no phrase
        // start fits within the last 8 bars that do.
        int latest = -1, phrase = -1;
        for (int i = static_cast<int>(a.bars.size()) - 1; i >= 0; --i) {
            const double s = a.bars[static_cast<size_t>(i)];
            if (s < earliest || s < a.steadyFrom) break;
            if (s + len > aEnd + 0.5 * a.period) continue;
            if (latest < 0) {
                latest = i;
                if (aEnd - (s + len) < 0.5 * bar) {   // ends with the music: the song's last phrase
                    phrase = i;
                    break;
                }
            }
            if (a.phrase[static_cast<size_t>(i)] && latest - i <= 8) {
                phrase = i;
                break;
            }
            if (latest - i > 8) break;
        }
        const int pick = phrase >= 0 ? phrase : latest;
        if (pick < 0) continue;
        p.ok = true;
        p.outAt = a.bars[static_cast<size_t>(pick)];
        p.bars = n;
        p.length = len;
        break;
    }
    if (!p.ok) return fail("no mix point fits (the songs' ends are too short or the beat stops)");
    p.swapAt = (p.bars / 2) * bar;
    p.swapLength = 0.5 * a.period;
    p.entry = a.period;
    p.ramp = std::max(2.0, std::abs(speed - 1) / kRampPerSecond);
    return p;
}

std::vector<int64_t> beatFrames(const Grid& in, const Plan& p, uint32_t rate) {
    std::vector<int64_t> v;
    if (!p.ok || in.period <= 0) return v;
    const double from = p.inAt - in.period, to = p.inAt + p.length * p.speed + in.period;
    double t = in.phase + std::ceil((from - in.phase) / in.period) * in.period;
    for (; t <= to; t += in.period)
        if (t >= 0) v.push_back(std::llround(t * rate));
    return v;
}

// ---- crossover ------------------------------------------------------------------------------------------------------

void Crossover::configure(uint32_t rate, uint32_t channels) {
    if (rate == rate_ && channels == channels_) return;
    rate_ = rate;
    channels_ = channels;
    // RBJ low / high pass, Q = 1 / sqrt 2 (Butterworth); twice each = Linkwitz-Riley.
    const double w = 2 * kPi * kCrossoverHz / std::max<uint32_t>(rate, 1);
    const double cw = std::cos(w), alpha = std::sin(w) / (2 * std::numbers::sqrt2 / 2);
    const double a0 = 1 + alpha;
    lp_ = {(1 - cw) / 2 / a0, (1 - cw) / a0, (1 - cw) / 2 / a0, -2 * cw / a0, (1 - alpha) / a0};
    hp_ = {(1 + cw) / 2 / a0, -(1 + cw) / a0, (1 + cw) / 2 / a0, -2 * cw / a0, (1 - alpha) / a0};
    z_.assign(static_cast<size_t>(channels) * 8, 0.0);
}

void Crossover::reset() {
    std::fill(z_.begin(), z_.end(), 0.0);
    engaged_ = false;
}

void Crossover::split(const float* in, float* lo, float* hi) {
    auto stage = [](const Biquad& q, double* z, double x) {
        const double y = q.b0 * x + z[0];
        z[0] = q.b1 * x - q.a1 * y + z[1];
        z[1] = q.b2 * x - q.a2 * y;
        return y;
    };
    for (uint32_t c = 0; c < channels_; ++c) {
        double* z = z_.data() + static_cast<size_t>(c) * 8;
        const double x = in[c];
        lo[c] = static_cast<float>(stage(lp_, z + 2, stage(lp_, z, x)));
        hi[c] = static_cast<float>(stage(hp_, z + 6, stage(hp_, z + 4, x)));
    }
}

void Crossover::pass(float* p, size_t frames) {
    float lo[8], hi[8];
    if (channels_ == 0 || channels_ > 8) return;
    for (size_t i = 0; i < frames; ++i) {
        float* s = p + i * channels_;
        split(s, lo, hi);
        for (uint32_t c = 0; c < channels_; ++c) s[c] = lo[c] + hi[c];
    }
}

// ---- mixer --------------------------------------------------------------------------------------------------------

void Mixer::start(const Plan& p, uint32_t rate, uint32_t channels, bool outEngaged) {
    running_ = true;
    rate_ = rate;
    channels_ = channels;
    t_ = 0;
    const double r = static_cast<double>(rate);
    length_ = std::max<int64_t>(1, std::llround(p.length * r));
    end_ = length_;
    swap1_ = std::clamp<int64_t>(std::llround(p.swapAt * r), 1, length_);
    swap0_ = std::clamp<int64_t>(std::llround((p.swapAt - p.swapLength) * r), 0, swap1_ - 1);
    entry_ = outEngaged ? 0 : std::max<int64_t>(1, std::llround(p.entry * r));
    speed_ = p.speed;
    rampFrom_ = length_;
    ramp_ = std::max<int64_t>(1, std::llround(p.ramp * r));
    outEngaged_ = outEngaged;
    released_ = false;
    lo_.assign(channels, 0.f);
    hi_.assign(channels, 0.f);
}

void Mixer::stop() {
    running_ = false;
    released_ = false;
    t_ = 0;
}

double Mixer::tempoAt(int64_t t) const {
    if (!running_ || speed_ == 1.0) return 1.0;
    const int64_t from = released_ ? std::min(rampFrom_, releaseAt_) : rampFrom_;
    if (t < from) return speed_;
    if (t >= from + ramp_) return 1.0;
    return speed_ + (1.0 - speed_) * static_cast<double>(t - from) / static_cast<double>(ramp_);
}

Gains Mixer::gainsAt(int64_t t) const {
    Gains g;
    if (t >= end_) {
        g.outLo = g.outHi = 0;
        g.inLo = g.inHi = 1;
        return g;
    }
    const double u = std::clamp(static_cast<double>(t) / static_cast<double>(length_), 0.0, 1.0);
    g.outHi = static_cast<float>(std::cos(u * kPi / 2));
    g.inHi = static_cast<float>(std::sin(u * kPi / 2));
    const double q = std::clamp(static_cast<double>(t - swap0_) / static_cast<double>(swap1_ - swap0_), 0.0, 1.0);
    g.outLo = static_cast<float>(std::cos(q * kPi / 2));
    g.inLo = static_cast<float>(std::sin(q * kPi / 2));
    g.entry = entry_ <= 0 ? 1.f : static_cast<float>(std::clamp(static_cast<double>(t) / static_cast<double>(entry_), 0.0, 1.0));
    if (released_ && t >= releaseAt_) {
        const double r = std::clamp(static_cast<double>(t - releaseAt_) / static_cast<double>(releaseLen_), 0.0, 1.0);
        const float down = static_cast<float>(std::cos(r * kPi / 2)), up = static_cast<float>(std::sin(r * kPi / 2));
        g.outHi = frozen_.outHi * down;
        g.outLo = frozen_.outLo * down;
        g.inHi = frozen_.inHi + (1 - frozen_.inHi) * up;
        g.inLo = frozen_.inLo + (1 - frozen_.inLo) * up;
        g.entry = frozen_.entry + (1 - frozen_.entry) * static_cast<float>(r);
    }
    return g;
}

void Mixer::release(double seconds) {
    if (!overlapping() || released_) return;
    frozen_ = gainsAt(t_);
    released_ = true;
    releaseAt_ = t_;
    releaseLen_ = std::max<int64_t>(1, std::llround(seconds * rate_));
    end_ = std::min(end_, t_ + releaseLen_);
}

float Mixer::outSample(const Gains& g, float direct, float lo, float hi) const {
    return (1 - g.entry) * g.outHi * direct + g.entry * (g.outLo * lo + g.outHi * hi);
}

void Mixer::mix(float* in, size_t frames, const float* out, size_t have, float gainIn, float gainOut, Crossover& inPath,
                Crossover& outPath) {
    const uint32_t ch = channels_;
    for (size_t i = 0; i < frames; ++i) {
        const int64_t t = t_ + static_cast<int64_t>(i);
        const Gains g = gainsAt(t);
        float* s = in + i * ch;
        inPath.split(s, lo_.data(), hi_.data());
        for (uint32_t c = 0; c < ch; ++c) s[c] = gainIn * (g.inLo * lo_[c] + g.inHi * hi_[c]);
        if (i < have && t < end_) {
            const float* o = out + i * ch;
            outPath.split(o, lo_.data(), hi_.data());
            for (uint32_t c = 0; c < ch; ++c) s[c] += gainOut * outSample(g, o[c], lo_[c], hi_[c]);
        }
    }
    t_ += static_cast<int64_t>(frames);
}

void Mixer::mixOutOnly(float* dst, size_t frames, const float* out, size_t have, float gainOut, Crossover& outPath) {
    const uint32_t ch = channels_;
    for (size_t i = 0; i < frames; ++i) {
        const int64_t t = t_ + static_cast<int64_t>(i);
        float* s = dst + i * ch;
        if (i >= have || t >= end_) {
            for (uint32_t c = 0; c < ch; ++c) s[c] = 0.f;
            continue;
        }
        const Gains g = gainsAt(t);
        const float* o = out + i * ch;
        outPath.split(o, lo_.data(), hi_.data());
        for (uint32_t c = 0; c < ch; ++c) s[c] = gainOut * outSample(g, o[c], lo_[c], hi_[c]);
    }
    t_ += static_cast<int64_t>(frames);
}

// ---- decoding -------------------------------------------------------------------------------------------------------

Decoded decodeMono(const std::shared_ptr<ProgressiveBuffer>& buffer, const std::string& mimeType, double fromSec, double seconds,
                   const std::atomic<bool>* cancel) {
    Decoded d;
    auto cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    if (!buffer || buffer->waitForLength() < 0) {
        d.error = "no stream";
        return d;
    }
    Decoder dec;
    bool unsupported = false;
    if (FAILED(dec.open(buffer, mimeType, unsupported, RatePolicy{kRate}))) {
        d.error = unsupported ? "unsupported format" : "cannot decode";
        return d;
    }
    uint32_t rate = dec.sampleRate() ? dec.sampleRate() : kRate;
    uint32_t channels = dec.channels() ? dec.channels() : 2;
    d.duration = static_cast<double>(dec.durationHns()) / 1e7;
    if (fromSec < 0) fromSec = std::max(0.0, d.duration + fromSec);   // from the end
    const int64_t startHns = fromSec > 0.001 ? static_cast<int64_t>(fromSec * 1e7) : 0;
    if (startHns > 0 && FAILED(dec.seek(startHns))) {
        d.error = "cannot seek";
        return d;
    }
    const size_t want = static_cast<size_t>(seconds * rate);
    d.mono.reserve(want);
    std::vector<float> scratch;
    bool first = true;
    for (int guard = 0; guard < 1'000'000 && d.mono.size() < want; ++guard) {
        if (cancelled()) {
            d.error = "cancelled";
            return d;
        }
        scratch.clear();
        int64_t ts = -1;
        bool changed = false;
        HRESULT hr = S_OK;
        const Decoder::Status s = dec.read(scratch, ts, changed, hr);
        if (s == Decoder::Status::Error) {
            if (d.mono.empty()) d.error = "decode failed";
            break;
        }
        if (changed) {
            if (dec.sampleRate() != rate && !d.mono.empty()) break;
            rate = dec.sampleRate() ? dec.sampleRate() : rate;
            channels = dec.channels() ? dec.channels() : channels;
        }
        const size_t frames = scratch.size() / channels;
        size_t skip = 0;
        if (first && frames > 0) {
            // A seek lands on a packet at or before the target: drop what lies before it. The song time of the first
            // kept sample is its time stamp (as the playing track counts it).
            const int64_t t0 = ts >= 0 ? ts : startHns;
            if (t0 < startHns) skip = std::min(frames, static_cast<size_t>(std::llround((startHns - t0) * static_cast<double>(rate) / 1e7)));
            d.from = (static_cast<double>(t0) + static_cast<double>(skip) * 1e7 / rate) / 1e7;
            if (skip < frames) first = false;
        }
        for (size_t i = skip; i < frames && d.mono.size() < want; ++i) {
            float v = 0;
            for (uint32_t c = 0; c < channels; ++c) v += scratch[i * channels + c];
            d.mono.push_back(v / static_cast<float>(channels));
        }
        if (s == Decoder::Status::EndOfStream) break;
    }
    if (rate != kRate && d.error.empty()) d.error = "unexpected rate";
    return d;
}

} // namespace st::audio::automix
