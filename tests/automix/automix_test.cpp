// Developer test for AutoMix (audio/AutoMix, docs/DEVELOPMENT.md 3.80), on synthetic music:
//   grids      beat grids of synthetic songs (kicks, a click marker on every beat, offbeat hats, a bass note per bar, a
//              crash every 8 bars, a pad) at 90-174 BPM and odd phases: tempo, beat phase (ms against the truth), the
//              downbeat, bars, the steady span past a silent / spoken / beatless intro and before a fade-out; a pad
//              alone and speech alone give no steady beat
//   plans      mix points of song pairs: the mix-out point is a true downbeat of the outgoing song, the mix-in point the
//              incoming song's first downbeat after its intro, the overlap's bars / length / tempo factor, half / double
//              tempo, the reasons there is no plan (tempos far apart, no beat, short songs, too late)
//   mixer      the crossover (flat allpass sum, the split's slopes), gain curves (equal power, continuity per sample with
//              and without release, the bass swap window), the tempo schedule (constant in the overlap, ramp bounds)
//   render     transitions rendered offline as the engine does (Mixer + TimeStretch at 48 kHz): beat alignment error
//              (ms) of the two songs' click markers over the overlap, no jump where the mix starts, the bass swap,
//              tempo back to 1; written as WAV files (the mix and each song's part) to look at / listen to
//   engine     (needs an audio device; not in the default run) the real AudioEngine on generated WAV files at volume
//              0, its output read back through the waveform tap: an AutoMix of two songs (events, positions, clock rate,
//              beat alignment of the heard mix), a crossfade into a song shorter than the fade (the outgoing song keeps
//              fading, no cliff, onEnded order) and into a song that decodes to nothing (no crossfade, onEnded(A, B)
//              then onEnded(B, 0)); mixes cut short by a speed change, a seek and an open (how soon the overlap is
//              over, the track, position and clock rate after it, the events)
//   automix_test [section...] [--out <dir>]     (default: every offline section; WAVs only with --out)
//   automix_test songs <dir>                     (writes the app's listen-test songs, see main)
#include "audio/AudioEngine.h"
#include "audio/AutoMix.h"
#include "audio/TimeStretch.h"

#include "../common/TestPlatform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <numbers>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace st::audio;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;
fs::path g_out;   // --out: where renders go

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

constexpr double kPi = std::numbers::pi;

// ---- synthetic songs --------------------------------------------------------------------------------------------------

struct Song {
    double bpm = 124;
    double firstDownbeat = 0.5;      // s
    double length = 60;              // s
    double drumsFrom = 0, drumsTo = 1e9;   // where kicks / hats / clicks play
    double soundFrom = 0;            // silence before this
    double speechFrom = -1, speechTo = -1;   // a spoken part (noise syllables at random times)
    bool pad = true;                 // a held chord under everything (from soundFrom)
    bool noise = true;               // offbeat hats and a crash every 8 bars (off: clean click markers to measure)
    bool hannClick = false;          // the marker as an 8 ms Hann-shaped tone burst (found in a mix: hannClickAt)
    double fadeFrom = -1;            // a fade-out to the end
    double clickHz = 1000;           // the beat marker's pitch (tells the songs apart in a mix)
    double bassBase = 55;            // the bass notes' root
    unsigned seed = 1;

    double beat() const { return 60.0 / bpm; }
    // True beat times (all of them, from the first downbeat back to 0 as well) inside the drum part.
    std::vector<double> beats() const {
        std::vector<double> v;
        double t = firstDownbeat;
        while (t - beat() >= 0) t -= beat();
        for (; t < length; t += beat())
            if (t >= drumsFrom && t < drumsTo && t >= soundFrom) v.push_back(t);
        return v;
    }
    bool isDownbeat(double t) const {
        const double k = (t - firstDownbeat) / beat();
        const long r = std::lround(k);
        return std::abs(k - r) < 1e-6 && ((r % 4) + 4) % 4 == 0;
    }
};

// Mono or stereo PCM of `s` at `rate`.
std::vector<float> render(const Song& s, uint32_t rate, uint32_t channels) {
    const size_t n = static_cast<size_t>(s.length * rate);
    std::vector<float> m(n, 0.f);
    std::mt19937 rng(s.seed * 7919 + rate);
    std::uniform_real_distribution<float> uni(-1.f, 1.f);
    auto add = [&](double at, double len, const std::function<float(double)>& f) {
        const size_t a = static_cast<size_t>(std::max(0.0, at) * rate), b = std::min(n, static_cast<size_t>((at + len) * rate));
        for (size_t i = a; i < b; ++i) m[i] += f(static_cast<double>(i) / rate - at);
    };
    const double beat = s.beat();
    for (double t : s.beats()) {
        const bool down = s.isDownbeat(t);
        const double kick = down ? 0.75 : 0.55;
        double ph = 0;
        add(t, 0.3, [&](double x) {
            ph += 2 * kPi * (48 + 80 * std::exp(-x * 35)) / rate;
            return static_cast<float>(kick * std::sin(ph) * std::exp(-x * 11));
        });
        if (s.hannClick)
            add(t, 0.008, [&](double x) {
                return static_cast<float>(0.25 * std::sin(2 * kPi * s.clickHz * x) * (0.5 - 0.5 * std::cos(2 * kPi * x / 0.008)));
            });
        else
            add(t, 0.02, [&](double x) { return static_cast<float>(0.25 * std::sin(2 * kPi * s.clickHz * x) * std::exp(-x * 220)); });
        float last = 0;
        if (s.noise) add(t + beat / 2, 0.04, [&](double x) {
            const float nz = uni(rng);
            const float v = (nz - last) * 0.5f;
            last = nz;
            return static_cast<float>(0.12 * v * std::exp(-x * 90));
        });
        const double k = (t - s.firstDownbeat) / beat;
        if (s.noise && down && ((std::lround(k) / 4) % 8 + 8) % 8 == 0) {   // a crash every 8 bars: phrases
            add(t, 1.2, [&](double x) { return static_cast<float>(0.10 * uni(rng) * std::exp(-x * 3)); });
        }
    }
    // Bass: a note per bar (four notes, a new set every 8 bars), from the first downbeat on while the drums play.
    static const double kSteps[8][4] = {{0, 0, 3, 5}, {0, 7, 5, 3}, {5, 5, 3, 0}, {3, 5, 7, 10},
                                        {0, 3, 0, 5}, {7, 5, 3, 2}, {0, 0, 5, 7}, {10, 7, 5, 3}};
    for (double t = s.firstDownbeat; t < s.length; t += 4 * beat) {
        if (t < s.drumsFrom || t >= s.drumsTo || t < s.soundFrom) continue;
        const long bar = std::lround((t - s.firstDownbeat) / (4 * beat));
        const double f = s.bassBase * std::pow(2.0, kSteps[(bar / 8) % 8][bar % 4] / 12.0);
        add(t, 4 * beat, [&](double x) {
            const double env = std::min(1.0, x * 50) * std::min(1.0, (4 * beat - x) * 50);
            return static_cast<float>(0.22 * env * std::sin(2 * kPi * f * x));
        });
    }
    if (s.pad)
        add(s.soundFrom, s.length - s.soundFrom, [&](double x) {
            double v = 0;
            for (double f : {220.0, 277.2, 329.6}) v += std::sin(2 * kPi * f * x);
            return static_cast<float>(0.04 * v * (0.8 + 0.2 * std::sin(2 * kPi * 0.1 * x)) * std::min(1.0, x * 2));
        });
    if (s.speechFrom >= 0) {
        // Syllables: 80-250 ms of buzzy, formant-ish noise at irregular times with pauses.
        std::uniform_real_distribution<double> len(0.08, 0.25), gap(0.04, 0.22), amp(0.15, 0.5), pitch(110, 190);
        for (double t = s.speechFrom; t < s.speechTo;) {
            const double l = len(rng), a = amp(rng), p = pitch(rng);
            double ph = 0, lp = 0;
            add(t, l, [&](double x) {
                ph += 2 * kPi * p / rate;
                const double buzz = std::fmod(ph, 2 * kPi) / kPi - 1;
                lp += 0.3 * (uni(rng) * 0.5 + buzz - lp);
                const double env = std::sin(kPi * x / l);
                return static_cast<float>(a * env * lp);
            });
            t += l + gap(rng);
        }
    }
    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / rate;
        if (t < s.soundFrom) m[i] = 0;
        if (s.fadeFrom >= 0 && t > s.fadeFrom) m[i] *= static_cast<float>(std::max(0.0, 1 - (t - s.fadeFrom) / (s.length - s.fadeFrom)));
    }
    if (channels == 1) return m;
    std::vector<float> st(n * channels);
    for (size_t i = 0; i < n; ++i)
        for (uint32_t c = 0; c < channels; ++c) st[i * channels + c] = m[i];
    return st;
}

void writeWavFloat(const fs::path& path, const std::vector<float>& pcm, uint32_t rate, uint32_t channels) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    const uint32_t data = static_cast<uint32_t>(pcm.size() * 4);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4);
    u32(36 + data);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(3);
    u16(static_cast<uint16_t>(channels));
    u32(rate);
    u32(rate * channels * 4);
    u16(static_cast<uint16_t>(channels * 4));
    u16(32);
    f.write("data", 4);
    u32(data);
    f.write(reinterpret_cast<const char*>(pcm.data()), data);
}

void writeWav16(const fs::path& path, const std::vector<float>& pcm, uint32_t rate, uint32_t channels) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    std::vector<int16_t> s(pcm.size());
    for (size_t i = 0; i < pcm.size(); ++i) s[i] = static_cast<int16_t>(std::clamp(pcm[i], -1.f, 1.f) * 32000);
    const uint32_t data = static_cast<uint32_t>(s.size() * 2);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4);
    u32(36 + data);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(static_cast<uint16_t>(channels));
    u32(rate);
    u32(rate * channels * 2);
    u16(static_cast<uint16_t>(channels * 2));
    u16(16);
    f.write("data", 4);
    u32(data);
    if (data) f.write(reinterpret_cast<const char*>(s.data()), data);
}

// The true beat nearest to `t`, and whether it is a downbeat.
double nearestBeat(const Song& s, double t, bool* down = nullptr) {
    const double k = std::round((t - s.firstDownbeat) / s.beat());
    const double b = s.firstDownbeat + k * s.beat();
    if (down) *down = ((static_cast<long>(k) % 4) + 4) % 4 == 0;
    return b;
}

// ---- onset times in a rendered signal (one marker pitch) ----------------------------------------------------------

// Band-passes mono `x` around `hz` (two RBJ band-pass biquads, Q 4) and returns the times where its 1 ms envelope
// rises through 40 % of the following 30 ms's peak (sub-millisecond by interpolation), at least `minGap` apart.
std::vector<double> markerOnsets(const std::vector<float>& x, uint32_t rate, double hz, double minGap, double floorLevel) {
    const double w = 2 * kPi * hz / rate, q = 4, alpha = std::sin(w) / (2 * q), a0 = 1 + alpha;
    const double b0 = alpha / a0, b2 = -alpha / a0, a1 = -2 * std::cos(w) / a0, a2 = (1 - alpha) / a0;
    std::vector<float> y(x.size());
    double z[2][2] = {};
    for (size_t i = 0; i < x.size(); ++i) {
        double v = x[i];
        for (auto& s : z) {
            const double o = b0 * v + s[0];
            s[0] = -a1 * o + s[1];
            s[1] = b2 * v - a2 * o;
            v = o;
        }
        y[i] = static_cast<float>(v);
    }
    const size_t hop = rate / 1000;
    std::vector<float> env(y.size() / hop);
    for (size_t k = 0; k < env.size(); ++k) {
        float p = 0;
        for (size_t i = k * hop; i < (k + 1) * hop; ++i) p = std::max(p, std::fabs(y[i]));
        env[k] = p;
    }
    std::vector<double> out;
    double lastAt = -1e9;
    for (size_t k = 1; k + 30 < env.size(); ++k) {
        float peak = 0;
        for (size_t j = k; j < k + 30; ++j) peak = std::max(peak, env[j]);
        if (peak < floorLevel) continue;
        const float th = 0.4f * peak;
        if (env[k - 1] < th && env[k] >= th) {
            const double frac = (th - env[k - 1]) / std::max(1e-9f, env[k] - env[k - 1]);
            const double t = (static_cast<double>(k - 1) + frac) * hop / rate;
            if (t - lastAt >= minGap) {
                out.push_back(t);
                lastAt = t;
            }
        }
    }
    return out;
}

// ---- grids ---------------------------------------------------------------------------------------------------------

struct GridCheck {
    double phaseMs = 1e9;       // mean |grid - truth| of the beats inside the steady span
    double maxMs = 1e9;
    bool downbeats = false;     // every bar is a true downbeat (within 15 ms)
};

GridCheck checkGrid(const automix::Grid& g, const Song& s) {
    GridCheck c;
    if (g.bpm <= 0) return c;
    double sum = 0, mx = 0;
    int k = 0;
    for (double t = g.phase; t < g.steadyTo; t += g.period) {
        if (t < g.steadyFrom) continue;
        const double e = std::abs(t - nearestBeat(s, t)) * 1000;
        sum += e;
        mx = std::max(mx, e);
        ++k;
    }
    for (double t = g.phase; t > g.steadyFrom; t -= g.period) {
        const double e = std::abs(t - nearestBeat(s, t)) * 1000;
        sum += e;
        mx = std::max(mx, e);
        ++k;
    }
    c.phaseMs = k ? sum / k : 1e9;
    c.maxMs = mx;
    c.downbeats = !g.bars.empty();
    for (double b : g.bars) {
        bool down = false;
        const double nb = nearestBeat(s, b, &down);
        if (!down || std::abs(nb - b) > 0.015) c.downbeats = false;
    }
    return c;
}

automix::Grid gridOf(const Song& s, double from, double to, automix::Span span = automix::Span::Longest) {
    const auto pcm = render(s, automix::kRate, 1);
    const size_t a = static_cast<size_t>(std::max(0.0, from) * automix::kRate);
    const size_t b = std::min(pcm.size(), static_cast<size_t>(to * automix::kRate));
    return automix::analyze(pcm.data() + a, b - a, static_cast<double>(a) / automix::kRate, span);
}

void printGrid(const char* name, const automix::Grid& g, const Song& s, const GridCheck& c) {
    std::printf("  %-30s truth %6.1f  bpm %7.2f  phase err %5.2f ms (max %5.2f)  grid rms %5.2f ms  steady %6.2f-%6.2f  "
                "bars %2zu  down %s  sound %5.2f-%5.2f\n",
                name, s.bpm, g.bpm, c.phaseMs, c.maxMs, g.gridErrorMs, g.steadyFrom, g.steadyTo, g.bars.size(),
                c.downbeats ? "ok" : "WRONG", g.soundFrom, g.soundTo);
}

void sectionGrids() {
    std::printf("\n[grids]\n");
    struct Case {
        const char* name;
        Song s;
    };
    std::vector<Case> cases;
    for (double bpm : {90.0, 100.0, 118.0, 124.0, 128.0, 140.0, 150.0, 174.0}) {
        Song s;
        s.bpm = bpm;
        s.firstDownbeat = 0.137 + bpm / 1000;
        s.length = 50;
        s.seed = static_cast<unsigned>(bpm);
        cases.push_back({nullptr, s});
    }
    for (auto& c : cases) {
        const automix::Grid g = gridOf(c.s, 0, c.s.length);
        const GridCheck k = checkGrid(g, c.s);
        char name[64];
        std::snprintf(name, sizeof name, "loop %.0f BPM", c.s.bpm);
        printGrid(name, g, c.s, k);
        CHECK(std::abs(g.bpm - c.s.bpm) < 0.002 * c.s.bpm || std::abs(g.bpm - 2 * c.s.bpm) < 0.004 * c.s.bpm ||
              std::abs(g.bpm - c.s.bpm / 2) < 0.002 * c.s.bpm);
        CHECK(k.phaseMs < 4 && k.maxMs < 10);
        CHECK(k.downbeats);
        CHECK(g.steadyFrom < 3 && g.steadyTo > c.s.length - 3);
    }

    {   // 12 s of silence, then the song.
        Song s;
        s.bpm = 126;
        s.firstDownbeat = 12.0;
        s.soundFrom = 12.0;
        s.length = 40;
        const automix::Grid g = gridOf(s, 0, 40, automix::Span::First);
        const GridCheck k = checkGrid(g, s);
        printGrid("silent intro 12 s", g, s, k);
        CHECK(std::abs(g.soundFrom - 12.0) < 0.02);
        CHECK(g.steadyFrom > 11.5 && g.steadyFrom < 12.0 + 4 * s.beat());
        CHECK(!g.bars.empty() && std::abs(g.bars.front() - 12.0) < 0.01);
        CHECK(k.phaseMs < 4 && k.downbeats);
    }
    {   // 10 s of speech, then the beat.
        Song s;
        s.bpm = 120;
        s.firstDownbeat = 0.25;
        s.drumsFrom = 10.25;
        s.speechFrom = 0.3;
        s.speechTo = 10.0;
        s.pad = false;
        s.length = 40;
        const automix::Grid g = gridOf(s, 0, 40, automix::Span::First);
        const GridCheck k = checkGrid(g, s);
        printGrid("spoken intro 10 s", g, s, k);
        CHECK(g.bpm > 0);
        CHECK(g.steadyFrom > 9.5 && g.steadyFrom < 10.25 + 4 * s.beat());
        CHECK(!g.bars.empty() && g.bars.front() >= 10.2 && g.bars.front() < 10.25 + 8 * s.beat() + 0.01);
        CHECK(k.downbeats);
    }
    {   // 16 s of pad alone, then the drums.
        Song s;
        s.bpm = 132;
        s.firstDownbeat = 0.4;
        s.drumsFrom = 16.0;
        s.length = 45;
        const automix::Grid g = gridOf(s, 0, 45, automix::Span::First);
        const GridCheck k = checkGrid(g, s);
        printGrid("pad intro 16 s", g, s, k);
        CHECK(g.steadyFrom > 15.0 && g.steadyFrom < 16.0 + 4 * s.beat());
        CHECK(k.phaseMs < 4 && k.downbeats);
    }
    {   // Drums stop 12 s before the end (a beatless outro), and a fade-out of another song.
        Song s;
        s.bpm = 122;
        s.firstDownbeat = 0.31;
        s.length = 50;
        s.drumsTo = 38;
        const automix::Grid g = gridOf(s, 0, 50, automix::Span::Last);
        const GridCheck k = checkGrid(g, s);
        printGrid("beatless outro 12 s", g, s, k);
        CHECK(g.steadyTo > 36 && g.steadyTo < 38.6);
        CHECK(k.phaseMs < 4 && k.downbeats);
        Song f = s;
        f.drumsTo = 1e9;
        f.fadeFrom = 35;
        const automix::Grid h = gridOf(f, 0, 50, automix::Span::Last);
        printGrid("fade-out from 35 s", h, f, checkGrid(h, f));
        CHECK(h.bpm > 0);
        CHECK(h.barDb.size() > 4 && h.barDb.back() < h.barDb.front() - 6);
    }
    {   // No steady beat: a pad alone, speech alone, silence.
        Song p;
        p.drumsFrom = 1e9;
        p.length = 40;
        const automix::Grid a = gridOf(p, 0, 40);
        Song sp;
        sp.drumsFrom = 1e9;
        sp.pad = false;
        sp.speechFrom = 0;
        sp.speechTo = 40;
        sp.length = 40;
        const automix::Grid b = gridOf(sp, 0, 40);
        std::vector<float> zeros(automix::kRate * 30, 0.f);
        const automix::Grid c = automix::analyze(zeros.data(), zeros.size(), 0);
        std::printf("  pad: bpm %.1f bars %zu; speech: bpm %.1f bars %zu; silence: bpm %.1f\n", a.bpm, a.bars.size(), b.bpm,
                    b.bars.size(), c.bpm);
        CHECK(a.bars.empty());
        CHECK(b.bars.empty());
        CHECK(c.bpm == 0 && c.bars.empty());
    }
    {   // Phrases: the crash + new bass set every 8 bars shows as a phrase start.
        Song s;
        s.bpm = 125;
        s.firstDownbeat = 0.2;
        s.length = 60;
        const automix::Grid g = gridOf(s, 0, 60);
        int marked = 0, right = 0;
        for (size_t i = 0; i < g.bars.size(); ++i) {
            if (!g.phrase[i]) continue;
            ++marked;
            const long bar = std::lround((g.bars[i] - s.firstDownbeat) / (4 * s.beat()));
            if (bar % 8 == 0) ++right;
        }
        std::printf("  phrases: %d marked, %d on an 8-bar boundary (of %zu bars)\n", marked, right, g.bars.size());
        CHECK(marked >= 2 && right >= marked - 1);
    }
    {   // Timing: 50 s of audio (Debug build numbers: the engine analyses two such stretches per transition).
        Song s;
        s.length = 50;
        const auto pcm = render(s, automix::kRate, 1);
        const auto t0 = std::chrono::steady_clock::now();
        const automix::Grid g = automix::analyze(pcm.data(), pcm.size(), 0);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  analysis of 50 s: %.0f ms\n", ms);
        CHECK(g.bpm > 0);
    }
}

// ---- plans ---------------------------------------------------------------------------------------------------------

// The outgoing song's tail and the incoming song's head, analysed as the engine does.
automix::Plan planFor(const Song& a, const Song& b, double earliest, automix::Grid* ga = nullptr, automix::Grid* gb = nullptr) {
    const automix::Grid ta = gridOf(a, a.length - automix::kTailSeconds, a.length, automix::Span::Last);
    const automix::Grid hb = gridOf(b, 0, std::min(b.length, automix::kHeadSeconds), automix::Span::First);
    if (ga) *ga = ta;
    if (gb) *gb = hb;
    return automix::plan(ta, a.length, earliest, hb, b.length);
}

void printPlan(const char* name, const automix::Plan& p) {
    if (!p.ok) {
        std::printf("  %-34s no plan: %s\n", name, p.reason.c_str());
        return;
    }
    std::printf("  %-34s out %7.3f  in %6.3f  %2d bars %5.2f s  x%.4f (%.1f -> %.1f BPM)  swap %.2f s  ramp %.1f s\n", name,
                p.outAt, p.inAt, p.bars, p.length, p.speed, p.outBpm, p.inBpm, p.swapAt, p.ramp);
}

void sectionPlans() {
    std::printf("\n[plans]\n");
    Song a;
    a.bpm = 124;
    a.firstDownbeat = 0.42;
    a.length = 200;
    a.seed = 3;
    Song b;
    b.bpm = 128;
    b.firstDownbeat = 0.18;
    b.length = 180;
    b.clickHz = 2500;
    b.bassBase = 49;
    b.seed = 4;
    {
        const automix::Plan p = planFor(a, b, a.length - 45);
        printPlan("124 -> 128 BPM", p);
        CHECK(p.ok);
        bool down = false;
        CHECK(p.ok && std::abs(p.outAt - nearestBeat(a, p.outAt, &down)) < 0.006 && down);
        CHECK(p.ok && std::abs(p.inAt - nearestBeat(b, p.inAt, &down)) < 0.006 && down);
        CHECK(p.ok && p.inAt < 2.5);   // the first downbeat (0.18 s) or the next bar
        CHECK(p.ok && std::abs(p.speed - 124.0 / 128) < 0.0005);
        CHECK(p.ok && p.length >= automix::kMinOverlap && p.length <= automix::kMaxOverlap);
        CHECK(p.ok && p.outAt + p.length <= a.length + 0.01);
        CHECK(p.ok && p.outAt + p.length > a.length - 4 * 4 * a.beat());   // ends near the song's end
        CHECK(p.ok && p.outAt >= a.length - 45);
        CHECK(p.ok && std::abs(p.swapAt - p.length / 2) < 0.01 && p.ramp >= 2 && p.ramp < 8);
    }
    {   // The incoming song opens with 8 s of silence and a 6 s spoken bit: it starts at its first downbeat after them.
        Song c = b;
        c.soundFrom = 8.0;
        c.speechFrom = 8.0;
        c.speechTo = 14.0;
        c.drumsFrom = 14.2;
        c.firstDownbeat = 14.2;
        const automix::Plan p = planFor(a, c, a.length - 45);
        printPlan("intro: silence + speech", p);
        CHECK(p.ok && p.inAt >= 14.19 && p.inAt < 14.2 + 4 * c.beat() * 2 + 0.01);
        bool down = false;
        CHECK(p.ok && std::abs(p.inAt - nearestBeat(c, p.inAt, &down)) < 0.006 && down);
    }
    {   // An outgoing song whose drums stop 20 s before its end: the mix ends by then.
        Song c = a;
        c.drumsTo = c.length - 20;
        const automix::Plan p = planFor(c, b, c.length - 50);
        printPlan("outro without beat 20 s", p);
        CHECK(p.ok && p.outAt + p.length <= c.length - 20 + 0.6);
    }
    {   // A fade-out over the last 20 s: the overlap ends by the time it is 9 dB down (+ a bar).
        Song c = a;
        c.fadeFrom = c.length - 20;
        const automix::Plan p = planFor(c, b, c.length - 50);
        printPlan("fade-out 20 s", p);
        const double down9 = c.fadeFrom + 20 * (1 - std::pow(10.0, -9.0 / 20));
        CHECK(p.ok && p.outAt + p.length <= down9 + 2 * 4 * c.beat());
    }
    {   // Half tempo: 140 against 70 plays at 1x, beat on every other beat.
        Song c = a, d = b;
        c.bpm = 140;
        d.bpm = 71;
        const automix::Plan p = planFor(c, d, c.length - 45);
        printPlan("140 -> 71 (half)", p);
        CHECK(p.ok && std::abs(p.speed - 140.0 / 142) < 0.001);
    }
    {   // Too far apart, no beat, short songs, too late.
        Song c = a, d = b;
        c.bpm = 120;
        d.bpm = 140;
        const automix::Plan apart = planFor(c, d, c.length - 45);
        printPlan("120 -> 140", apart);
        CHECK(!apart.ok);
        Song pad = b;
        pad.drumsFrom = 1e9;
        const automix::Plan none = planFor(a, pad, a.length - 45);
        printPlan("-> pad", none);
        CHECK(!none.ok);
        Song shortB = b;
        shortB.length = 14;
        const automix::Plan shortIn = planFor(a, shortB, a.length - 45);
        printPlan("-> 14 s song", shortIn);
        CHECK(!shortIn.ok);
        Song shortA = a;
        shortA.length = 20;
        const automix::Plan shortOut = planFor(shortA, b, 0);
        printPlan("20 s song ->", shortOut);
        CHECK(!shortOut.ok || shortOut.length <= 10.1);
        const automix::Plan late = planFor(a, b, a.length - 5);
        printPlan("earliest 5 s before the end", late);
        CHECK(!late.ok);
    }
    {   // 30 s songs: a short overlap that fits.
        Song c = a, d = b;
        c.length = 30;
        d.length = 30;
        const automix::Plan p = planFor(c, d, 5);
        printPlan("30 s -> 30 s", p);
        CHECK(p.ok && p.length <= 0.5 * (30 - p.inAt) / p.speed + 0.01);
    }
}

// ---- mixer ---------------------------------------------------------------------------------------------------------

automix::Plan simplePlan(double beat, int bars, double speed) {
    automix::Plan p;
    p.ok = true;
    p.beat = beat;
    p.bars = bars;
    p.length = bars * 4 * beat;
    p.speed = speed;
    p.swapAt = (bars / 2) * 4 * beat;
    p.swapLength = 0.5 * beat;
    p.entry = beat;
    p.ramp = std::max(2.0, std::abs(speed - 1) / automix::kRampPerSecond);
    return p;
}

void sectionMixer() {
    std::printf("\n[mixer]\n");
    constexpr uint32_t R = 48000;
    {   // Crossover: lo + hi is flat (an allpass); the split's slopes.
        double worstDb = 0, loAt40 = 0, hiAt40 = 0, loAt1k = 0, hiAt1k = 0;
        for (double hz : {30.0, 40.0, 80.0, 160.0, 320.0, 1000.0, 5000.0, 15000.0}) {
            automix::Crossover x;
            x.configure(R, 1);
            double sum2 = 0, lo2 = 0, hi2 = 0, in2 = 0;
            for (uint32_t i = 0; i < R; ++i) {
                const float v = static_cast<float>(std::sin(2 * kPi * hz * i / R));
                float lo = 0, hi = 0;
                x.split(&v, &lo, &hi);
                if (i < R / 2) continue;   // settled
                sum2 += (lo + hi) * (lo + hi);
                lo2 += lo * lo;
                hi2 += hi * hi;
                in2 += v * v;
            }
            const double db = 10 * std::log10(sum2 / in2);
            worstDb = std::max(worstDb, std::abs(db));
            if (hz == 40) {
                loAt40 = 10 * std::log10(lo2 / in2);
                hiAt40 = 10 * std::log10(hi2 / in2);
            }
            if (hz == 1000) {
                loAt1k = 10 * std::log10(lo2 / in2);
                hiAt1k = 10 * std::log10(hi2 / in2);
            }
        }
        std::printf("  crossover: sum within %.3f dB; 40 Hz lo %.1f / hi %.1f dB; 1 kHz lo %.1f / hi %.1f dB\n", worstDb, loAt40,
                    hiAt40, loAt1k, hiAt1k);
        CHECK(worstDb < 0.01);
        CHECK(hiAt40 < -40 && loAt40 > -0.5);
        CHECK(loAt1k < -60 && hiAt1k > -0.1);
    }
    for (bool released : {false, true}) {
        for (bool engaged : {false, true}) {
            automix::Mixer m;
            const automix::Plan p = simplePlan(60.0 / 124, 8, 124.0 / 128);
            m.start(p, R, 2, engaged);
            const int64_t total = m.overlapFrames() + R;
            const int64_t releaseAt = m.overlapFrames() / 3;
            automix::Gains prev = m.gainsAt(0);
            double maxStep = 0, maxPowerErr = 0, maxRampStep = 0;
            double prevTempo = m.tempoAt(0);
            bool tempoInRange = true;
            for (int64_t t = 1; t < total; ++t) {
                if (released && t == releaseAt) {
                    for (int64_t k = m.elapsed(); k < t; k += 1) m.advance(1);
                    m.release(0.5);
                }
                const automix::Gains g = m.gainsAt(t);
                for (float d : {g.outLo - prev.outLo, g.outHi - prev.outHi, g.inLo - prev.inLo, g.inHi - prev.inHi, g.entry - prev.entry})
                    maxStep = std::max(maxStep, static_cast<double>(std::fabs(d)));
                if (!released) maxPowerErr = std::max(maxPowerErr, std::abs(g.outHi * g.outHi + g.inHi * g.inHi - 1.0));
                const double tempo = m.tempoAt(t);
                maxRampStep = std::max(maxRampStep, std::abs(tempo - prevTempo));
                tempoInRange = tempoInRange && tempo >= std::min(1.0, p.speed) - 1e-12 && tempo <= std::max(1.0, p.speed) + 1e-12;
                prevTempo = tempo;
                prev = g;
            }
            const automix::Gains end = m.gainsAt(total);
            std::printf("  gains (%s, %s): max step/sample %.6f, power err %.6f, tempo step %.2e/sample, end %.2f/%.2f/%.2f/%.2f\n",
                        released ? "released" : "planned", engaged ? "engaged" : "entry", maxStep, maxPowerErr, maxRampStep,
                        end.outLo, end.outHi, end.inLo, end.inHi);
            CHECK(maxStep < 0.002);   // no jump: the steepest curve (the swap, the release) moves < 0.2 % a sample
            if (!released) CHECK(maxPowerErr < 1e-5);
            CHECK(maxRampStep <= automix::kRampPerSecond / R * 1.01 + (released ? 0 : 0));
            CHECK(tempoInRange);
            CHECK(end.outLo == 0 && end.outHi == 0 && end.inLo == 1 && end.inHi == 1);
            CHECK(m.tempoAt(total + static_cast<int64_t>(p.ramp * R)) == 1.0);
        }
    }
    {   // Swap window: before it the incoming lows are out and the outgoing ones in; after it the other way round.
        automix::Mixer m;
        const automix::Plan p = simplePlan(0.5, 8, 1.0);
        m.start(p, R, 2, true);
        const int64_t s0 = static_cast<int64_t>((p.swapAt - p.swapLength) * R), s1 = static_cast<int64_t>(p.swapAt * R);
        const automix::Gains before = m.gainsAt(s0 - 1), after = m.gainsAt(s1 + 1), mid = m.gainsAt((s0 + s1) / 2);
        std::printf("  swap: before lo %.2f/%.2f, middle %.2f/%.2f, after %.2f/%.2f\n", before.outLo, before.inLo, mid.outLo, mid.inLo,
                    after.outLo, after.inLo);
        CHECK(before.outLo > 0.9999f && before.inLo < 1e-4f && after.outLo < 1e-4f && after.inLo > 0.9999f);
        CHECK(std::abs(mid.outLo * mid.outLo + mid.inLo * mid.inLo - 1) < 1e-3);
        CHECK(m.tempoAt(0) == 1.0 && !m.ramping());
    }
}

// ---- render --------------------------------------------------------------------------------------------------------

struct Rendered {
    std::vector<float> mix;   // stereo
    int64_t start = 0;        // output frame the overlap starts at
    int64_t overlap = 0;      // its frames
};

// The engine's transition, offline: A up to the mix-out point as it is, then the Mixer over A (1x) and B (through
// TimeStretch at the mixer's tempo from its mix-in point), then B alone until its tempo is back at 1, plus `tailSec`.
// `part`: 0 = the mix, 1 = A's part only (B silenced after the stretch), 2 = B's part only.
Rendered renderTransition(const std::vector<float>& A, const std::vector<float>& B, const automix::Plan& p, const automix::Grid& gb,
                          uint32_t R, int part, bool anchors = true, double tailSec = 4) {
    constexpr uint32_t ch = 2;
    Rendered r;
    automix::Mixer m;
    automix::Crossover in, out;
    in.configure(R, ch);
    out.configure(R, ch);
    TimeStretch ts;
    ts.configure(R, ch);
    const int64_t S = std::llround(p.outAt * R), B0 = std::llround(p.inAt * R);
    r.start = S;
    r.mix.assign(static_cast<size_t>(S) * ch, 0.f);
    if (part != 2) std::copy(A.begin(), A.begin() + S * ch, r.mix.begin());
    m.start(p, R, ch, false);
    in.engage();
    r.overlap = m.overlapFrames();
    // As the engine does: a stretched song starts the stretcher's mean lead earlier.
    ts.setTempo(p.speed);
    const int64_t lead = p.speed != 1.0 ? std::llround(ts.meanLead()) : 0;
    if (anchors) ts.setAnchors(automix::beatFrames(gb, p, R));
    int64_t aPos = S, bPos = B0 - lead;
    const int64_t bFrames = static_cast<int64_t>(B.size() / ch);
    std::vector<float> bb, ab;
    int64_t after = 0;
    const size_t block = 480;
    while (after < static_cast<int64_t>(tailSec * R)) {
        bb.assign(block * ch, 0.f);
        size_t got = 0;
        const double tempo = m.tempo();
        if (tempo != 1.0 || !ts.empty()) {
            ts.setTempo(tempo);
            int64_t fp = 0;
            auto pull = [&](float* d, size_t k, int64_t& first) {
                first = bPos;
                const size_t n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(k), bFrames - bPos));
                std::copy(B.begin() + bPos * ch, B.begin() + (bPos + static_cast<int64_t>(n)) * ch, d);
                bPos += static_cast<int64_t>(n);
                return n;
            };
            got = tempo != 1.0 ? ts.process(bb.data(), block, fp, pull, [&] { return bPos >= bFrames; })
                               : ts.process(bb.data(), block, fp, nullptr, [] { return true; });
            if (got < block && tempo == 1.0 && ts.empty()) {
                const size_t n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(block - got), bFrames - bPos));
                std::copy(B.begin() + bPos * ch, B.begin() + (bPos + static_cast<int64_t>(n)) * ch, bb.begin() + got * ch);
                bPos += static_cast<int64_t>(n);
                got += n;
            }
        } else {
            const size_t n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(block), bFrames - bPos));
            std::copy(B.begin() + bPos * ch, B.begin() + (bPos + static_cast<int64_t>(n)) * ch, bb.begin());
            bPos += static_cast<int64_t>(n);
            got = n;
        }
        if (got == 0) break;
        bb.resize(got * ch);
        if (part == 1) std::fill(bb.begin(), bb.end(), 0.f);
        if (m.overlapping()) {
            const size_t have = static_cast<size_t>(std::clamp<int64_t>(static_cast<int64_t>(A.size() / ch) - aPos, 0, static_cast<int64_t>(got)));
            ab.assign(got * ch, 0.f);
            if (part != 2) std::copy(A.begin() + aPos * ch, A.begin() + (aPos + static_cast<int64_t>(have)) * ch, ab.begin());
            aPos += static_cast<int64_t>(got);
            m.mix(bb.data(), got, ab.data(), have, 1.f, 1.f, in, out);
        } else {
            in.pass(bb.data(), got);
            m.advance(got);
            if (!m.ramping() && ts.empty()) after += static_cast<int64_t>(got);
        }
        r.mix.insert(r.mix.end(), bb.begin(), bb.end());
    }
    return r;
}

std::vector<float> monoOf(const std::vector<float>& st) {
    std::vector<float> m(st.size() / 2);
    for (size_t i = 0; i < m.size(); ++i) m[i] = 0.5f * (st[2 * i] + st[2 * i + 1]);
    return m;
}

// Low-band (< 100 Hz) RMS of mono x over [a, b) seconds.
double lowRms(const std::vector<float>& x, uint32_t R, double a, double b) {
    const double w = 2 * kPi * 100 / R, cw = std::cos(w), alpha = std::sin(w) / std::sqrt(2.0), a0 = 1 + alpha;
    const double b0 = (1 - cw) / 2 / a0, b1 = (1 - cw) / a0, b2 = b0, a1 = -2 * cw / a0, a2 = (1 - alpha) / a0;
    double z1 = 0, z2 = 0, s = 0;
    size_t n = 0;
    const size_t ia = static_cast<size_t>(std::max(0.0, a - 0.5) * R), ib = std::min(x.size(), static_cast<size_t>(b * R));
    for (size_t i = ia; i < ib; ++i) {
        const double y = b0 * x[i] + z1;
        z1 = b1 * x[i] - a1 * y + z2;
        z2 = b2 * x[i] - a2 * y;
        if (static_cast<double>(i) >= a * R) {
            s += y * y;
            ++n;
        }
    }
    return n ? std::sqrt(s / n) : 0;
}

struct Alignment {
    int count = 0;
    double meanMs = 0, maxMs = 0, firstMs = 0, lastMs = 0;
    double biasMs = 0;   // mean signed (B - A)
};

// Where a song's beat marker (the click: a `hz` tone burst decaying at 220/s) sits within +-`window` s of `expect`:
// the peak of a matched filter (correlation with the click itself), sub-sample by parabolic interpolation.
double clickAt(const std::vector<float>& x, uint32_t R, double hz, double expect, double window, double* peak = nullptr) {
    const size_t taps = R / 50;   // 20 ms
    std::vector<float> c(taps);
    for (size_t i = 0; i < taps; ++i) c[i] = static_cast<float>(std::sin(2 * kPi * hz * i / R) * std::exp(-220.0 * i / R));
    const long lo = std::max(0L, static_cast<long>((expect - window) * R));
    const long hi = std::min(static_cast<long>(x.size()) - static_cast<long>(taps) - 1, static_cast<long>((expect + window) * R));
    std::vector<double> y;
    for (long l = lo; l <= hi; ++l) {
        double s = 0;
        for (size_t i = 0; i < taps; ++i) s += x[static_cast<size_t>(l) + i] * c[i];
        y.push_back(s);
    }
    if (y.size() < 3) return expect;
    const size_t k = static_cast<size_t>(std::max_element(y.begin() + 1, y.end() - 1) - y.begin());
    if (peak) *peak = y[k];
    const double den = y[k - 1] - 2 * y[k] + y[k + 1];
    const double d = std::abs(den) > 1e-12 ? 0.5 * (y[k - 1] - y[k + 1]) / den : 0;
    return (static_cast<double>(lo) + static_cast<double>(k) + d) / R;
}

// A Hann-shaped `hz` burst (Song::hannClick) within +-`window` s of `expect` in a mix: the peak of the complex matched
// filter's magnitude (phase-blind; the window's low sidelobes keep the other song's burst and the kicks out), its start
// time and its level (the burst's amplitude) in `level`.
double hannClickAt(const std::vector<float>& x, uint32_t R, double hz, double expect, double window, double& level) {
    const size_t taps = static_cast<size_t>(0.008 * R);
    std::vector<double> cr(taps), ci(taps);
    double wsum = 0;
    for (size_t i = 0; i < taps; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2 * kPi * static_cast<double>(i) / static_cast<double>(taps));
        cr[i] = w * std::cos(2 * kPi * hz * i / R);
        ci[i] = -w * std::sin(2 * kPi * hz * i / R);
        wsum += w * w;
    }
    const long lo = std::max(0L, static_cast<long>((expect - window) * R));
    const long hi = std::min(static_cast<long>(x.size()) - static_cast<long>(taps) - 1, static_cast<long>((expect + window) * R));
    std::vector<double> y;
    for (long l = lo; l <= hi; ++l) {
        double re = 0, im = 0;
        for (size_t i = 0; i < taps; ++i) {
            re += x[static_cast<size_t>(l) + i] * cr[i];
            im += x[static_cast<size_t>(l) + i] * ci[i];
        }
        y.push_back(std::sqrt(re * re + im * im));
    }
    level = 0;
    if (y.size() < 3) return expect;
    const size_t k = static_cast<size_t>(std::max_element(y.begin() + 1, y.end() - 1) - y.begin());
    level = 2 * y[k] / wsum;   // a burst of amplitude A gives A * sum(w^2) / 2
    const double den = y[k - 1] - 2 * y[k] + y[k + 1];
    const double d = std::abs(den) > 1e-12 ? 0.5 * (y[k - 1] - y[k + 1]) / den : 0;
    return (static_cast<double>(lo) + static_cast<double>(k) + d) / R;
}

// B's beats in [from, to) (output seconds, expected at `bBeats`) against A's beats `aBeats`, both located in their own
// renders by the matched filter; B beats with no A beat within 60 ms (half tempo) are left out.
Alignment alignClicks(const std::vector<float>& ma, const std::vector<float>& mb, uint32_t R, double aHz, double bHz,
                      const std::vector<double>& aBeats, const std::vector<double>& bBeats, double from, double to) {
    Alignment r;
    double sum = 0, bias = 0;
    for (double tb : bBeats) {
        if (tb < from || tb >= to) continue;
        double ta = 1e9;
        for (double u : aBeats)
            if (std::abs(u - tb) < std::abs(ta - tb)) ta = u;
        if (std::abs(ta - tb) > 0.06) continue;
        const double ha = clickAt(ma, R, aHz, ta, 0.03), hb = clickAt(mb, R, bHz, tb, 0.03);
        const double ms = (hb - ha) * 1000;
        if (std::getenv("AUTOMIX_VERBOSE"))
            std::printf("      beat at %.3f: A %+.2f ms, B %+.2f ms off the expected time -> %+.2f ms\n", tb, (ha - ta) * 1000,
                        (hb - tb) * 1000, ms);
        if (r.count == 0) r.firstMs = std::abs(ms);
        r.lastMs = std::abs(ms);
        sum += std::abs(ms);
        bias += ms;
        r.maxMs = std::max(r.maxMs, std::abs(ms));
        ++r.count;
    }
    r.meanMs = r.count ? sum / r.count : 1e9;
    r.biasMs = r.count ? bias / r.count : 0;
    return r;
}

// Each of B's markers in [from, to) (s) against the nearest of A's.
Alignment align(const std::vector<double>& a, const std::vector<double>& b, double from, double to) {
    Alignment r;
    double sum = 0, bias = 0;
    for (double t : b) {
        if (t < from || t >= to) continue;
        double best = 1e9;
        for (double u : a)
            if (std::abs(u - t) < std::abs(best)) best = t - u;
        if (std::abs(best) > 0.06) continue;   // no A beat there (outside the overlap, or half tempo)
        const double ms = std::abs(best) * 1000;
        if (r.count == 0) r.firstMs = ms;
        r.lastMs = ms;
        sum += ms;
        bias += best * 1000;
        r.maxMs = std::max(r.maxMs, ms);
        ++r.count;
    }
    r.meanMs = r.count ? sum / r.count : 1e9;
    r.biasMs = r.count ? bias / r.count : 0;
    return r;
}

void sectionRender() {
    std::printf("\n[render]\n");
    constexpr uint32_t R = 48000;
    struct Pair {
        const char* name;
        Song a, b;
    };
    std::vector<Pair> pairs;
    {
        Song a;
        a.bpm = 124;
        a.firstDownbeat = 0.42;
        a.length = 120;
        a.seed = 11;
        Song b;
        b.bpm = 128;
        b.firstDownbeat = 0.18;
        b.length = 90;
        b.clickHz = 2500;
        b.bassBase = 49;
        b.seed = 12;
        pairs.push_back({"124-to-128", a, b});
        Song c = a, d = b;
        c.bpm = 128;
        d.bpm = 121;
        d.firstDownbeat = 0.731;
        pairs.push_back({"128-to-121", c, d});
        Song e = a, f = b;
        e.bpm = 140;
        f.bpm = 71.2;
        pairs.push_back({"140-to-71-half", e, f});
        Song g = a, h = b;
        g.bpm = 100;
        h.bpm = 100;
        h.firstDownbeat = 0.05;
        pairs.push_back({"100-to-100", g, h});
    }
    for (const Pair& pr : pairs) {
        automix::Grid ga, gb;
        const automix::Plan p = planFor(pr.a, pr.b, pr.a.length - 45, &ga, &gb);
        printPlan(pr.name, p);
        CHECK(p.ok);
        if (!p.ok) continue;
        const auto A = render(pr.a, R, 2), B = render(pr.b, R, 2);
        const Rendered mix = renderTransition(A, B, p, gb, R, 0), onlyA = renderTransition(A, B, p, gb, R, 1),
                       onlyB = renderTransition(A, B, p, gb, R, 2);
        const auto ma = monoOf(onlyA.mix), mb = monoOf(onlyB.mix), mm = monoOf(mix.mix);
        const double s = static_cast<double>(mix.start) / R, e = s + static_cast<double>(mix.overlap) / R;
        // The plan against the truth: where B's true beats land at the planned tempo against A's true beats (the
        // analysis' and plan's precision; the drift over the overlap from a tempo error included).
        std::vector<double> aBeats, bBeats;
        double planMax = 0;
        for (double t : pr.a.beats()) aBeats.push_back(t);   // A plays as it is: output time = song time
        for (double t : pr.b.beats()) {
            if (t < p.inAt - 0.01) continue;
            const double out = p.outAt + (t - p.inAt) / p.speed;
            if (out >= e) break;
            bBeats.push_back(out);
            double closest = 1e9;
            for (double u : aBeats) closest = std::min(closest, std::abs(u - out));
            if (closest < 0.06) planMax = std::max(planMax, closest * 1000);
        }
        std::printf("    plan vs truth: max %.2f ms over the overlap\n", planMax);
        CHECK(planMax < 3);
        // What is heard: each song's click located in its own part of the render (the stretcher's jitter included);
        // the overlap's last 50 ms left out (the outgoing song is silent there).
        const Alignment al = alignClicks(ma, mb, R, pr.a.clickHz, pr.b.clickHz, aBeats, bBeats, s, e - 0.05);
        std::printf("    heard beat alignment: %d beats, mean |B - A| %.2f ms (bias %+.2f), max %.2f ms (first %.2f, last %.2f)\n",
                    al.count, al.meanMs, al.biasMs, al.maxMs, al.firstMs, al.lastMs);
        const int expect = static_cast<int>(p.length / p.beat * (p.speed * pr.b.bpm / pr.a.bpm < 0.75 ? 0.5 : 1.0)) - 2;
        CHECK(al.count >= expect);
        CHECK(al.meanMs < 2 && std::abs(al.biasMs) < 2 && al.maxMs < 6);
        if (p.speed != 1.0) {   // the same without beat anchors: the stretcher's free choice
            const Rendered freeB = renderTransition(A, B, p, gb, R, 2, false);
            const Alignment fr = alignClicks(ma, monoOf(freeB.mix), R, pr.a.clickHz, pr.b.clickHz, aBeats, bBeats, s, e - 0.05);
            std::printf("    without anchors: mean |B - A| %.2f ms (bias %+.2f), max %.2f ms\n", fr.meanMs, fr.biasMs, fr.maxMs);
        }
        // No jump where the mix starts: the first mixed frames are A's own.
        double jump = 0;
        for (int64_t i = mix.start - 2; i < mix.start + 48; ++i)
            jump = std::max(jump, static_cast<double>(std::fabs(mix.mix[static_cast<size_t>(i) * 2] - A[static_cast<size_t>(i) * 2])));
        std::printf("    start: |mix - A| over the first 1 ms %.5f\n", jump);
        CHECK(jump < 0.002);
        // Bass swap: before it the lows are A's (B's at least 18 dB under), after it B's.
        const double sw = s + p.swapAt;
        const double aBefore = lowRms(ma, R, s + 0.5, sw - p.beat), bBefore = lowRms(mb, R, s + 0.5, sw - p.beat);
        const double aAfter = lowRms(ma, R, sw + 0.1, e - 0.5), bAfter = lowRms(mb, R, sw + 0.1, e - 0.5);
        std::printf("    lows (< 100 Hz) before the swap A %.4f / B %.4f, after A %.4f / B %.4f\n", aBefore, bBefore, aAfter, bAfter);
        CHECK(bBefore < aBefore * 0.125);
        CHECK(aAfter < bAfter * 0.125);
        // The mix holds its level: RMS over each beat of the overlap within -4.5 .. +3 dB of the outgoing song's before.
        const double ref = [&] {
            double q = 0;
            const size_t a0 = static_cast<size_t>((s - 4) * R), a1 = static_cast<size_t>(s * R);
            for (size_t i = a0; i < a1; ++i) q += mm[i] * mm[i];
            return std::sqrt(q / (a1 - a0));
        }();
        double lo = 1e9, hi = -1e9;
        for (double t = s; t + p.beat < e; t += p.beat) {
            double q = 0;
            const size_t a0 = static_cast<size_t>(t * R), a1 = static_cast<size_t>((t + p.beat) * R);
            for (size_t i = a0; i < a1; ++i) q += mm[i] * mm[i];
            const double db = 20 * std::log10(std::sqrt(q / (a1 - a0)) / ref);
            lo = std::min(lo, db);
            hi = std::max(hi, db);
        }
        std::printf("    level over the overlap: %.1f .. %+.1f dB of the outgoing song's\n", lo, hi);
        CHECK(lo > -4.5 && hi < 3);
        // The rendered length after the overlap matches B's tempo ramp (the stretch gives back to 1x).
        const double outSec = static_cast<double>(mix.mix.size() / 2) / R;
        std::printf("    rendered %.1f s (overlap %.2f s from %.2f s)\n", outSec, static_cast<double>(mix.overlap) / R, s);
        if (!g_out.empty()) {
            const size_t from = static_cast<size_t>(std::max<int64_t>(0, mix.start - 8 * R)) * 2;
            auto cut = [&](const std::vector<float>& v) { return std::vector<float>(v.begin() + static_cast<std::ptrdiff_t>(from), v.end()); };
            writeWavFloat(g_out / (std::string(pr.name) + "-mix.wav"), cut(mix.mix), R, 2);
            writeWavFloat(g_out / (std::string(pr.name) + "-out.wav"), cut(onlyA.mix), R, 2);
            writeWavFloat(g_out / (std::string(pr.name) + "-in.wav"), cut(onlyB.mix), R, 2);
        }
    }
}

// ---- engine (an audio device) ----------------------------------------------------------------------------------------

// Reads the engine's waveform tap often enough to stitch the whole mono output together.
class Tap {
public:
    explicit Tap(AudioEngine& e) : e_(e) {
        th_ = std::thread([this] {
            std::vector<float> buf(4096);
            while (!stop_.load()) {
                AudioEngine::WaveInfo info;
                const bool ok = e_.waveform(buf.data(), 4096, &info);
                {
                    std::lock_guard lock(m_);
                    if (info.rate) rate_ = info.rate;
                    if (ok && info.position > last_) {
                        const uint64_t fresh = std::min<uint64_t>(info.position - last_, 4096);
                        if (info.position - last_ > 4096) gaps_ += info.position - last_ - 4096;
                        samples_.insert(samples_.end(), buf.end() - static_cast<std::ptrdiff_t>(fresh), buf.end());
                        last_ = info.position;
                    } else if (!ok) {
                        last_ = info.position;
                    }
                }
                Sleep(15);
            }
        });
    }
    ~Tap() {
        stop_.store(true);
        th_.join();
    }
    std::vector<float> take(uint32_t& rate, uint64_t& gaps) {
        std::lock_guard lock(m_);
        rate = rate_;
        gaps = gaps_;
        return samples_;
    }
    size_t size() {
        std::lock_guard lock(m_);
        return samples_.size();
    }

private:
    AudioEngine& e_;
    std::thread th_;
    std::atomic<bool> stop_{false};
    std::mutex m_;
    std::vector<float> samples_;
    uint64_t last_ = 0, gaps_ = 0;
    uint32_t rate_ = 0;
};

struct Events {
    std::mutex m;
    std::vector<std::pair<uint64_t, uint64_t>> ended;
    std::vector<DWORD> endedAt;
    std::vector<std::string> errors;
};

bool is(const std::pair<uint64_t, uint64_t>& e, uint64_t finished, uint64_t next) {
    return e.first == finished && e.second == next;
}

EngineEvents eventsInto(Events& ev) {
    EngineEvents e;
    e.onEnded = [&ev](uint64_t f, uint64_t n) {
        std::lock_guard lock(ev.m);
        ev.ended.push_back({f, n});
        ev.endedAt.push_back(GetTickCount());
    };
    e.onError = [&ev](ErrorKind, const std::string& msg, uint64_t) {
        std::lock_guard lock(ev.m);
        ev.errors.push_back(msg);
    };
    return e;
}

bool waitFor(const std::function<bool()>& f, DWORD ms) {
    const DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < ms) {
        if (f()) return true;
        Sleep(20);
    }
    return f();
}

StreamSource fileSource(const fs::path& p, uint64_t tag, int64_t durMs) {
    StreamSource s;
    s.localPath = p.wstring();
    s.mimeType = "audio/wav";
    s.durationMsHint = durMs;
    s.tag = tag;
    return s;
}

void sectionEngine(const fs::path& dir) {
    std::printf("\n[engine]\n");
    constexpr uint32_t R = 44100;
    // 1. AutoMix of two generated songs through the real engine.
    {
        Song a;
        a.bpm = 124;
        a.firstDownbeat = 0.42;
        a.length = 75;
        a.seed = 21;
        Song b;
        b.bpm = 128;
        b.firstDownbeat = 0.18;
        b.length = 60;
        b.clickHz = 2500;
        b.bassBase = 49;
        b.seed = 22;
        a.noise = b.noise = false;   // the heard mix holds both songs: their clicks alone must stand out
        a.hannClick = b.hannClick = true;
        const fs::path fa = dir / L"automix-a.wav", fb = dir / L"automix-b.wav";
        writeWav16(fa, render(a, R, 2), R, 2);
        writeWav16(fb, render(b, R, 2), R, 2);
        Events ev;
        AudioEngine engine(eventsInto(ev));
        engine.setVolume(0.f);
        StreamSource first = fileSource(fa, 1, 75000);
        first.transition = Transition::AutoMix;   // as the player marks every song in AutoMix mode
        engine.open(first, 30000);
        StreamSource next = fileSource(fb, 2, 60000);
        next.crossfadeMs = 6000;
        next.transition = Transition::AutoMix;
        Tap tap(engine);
        waitFor([&] { return engine.state() == State::Playing; }, 5000);
        engine.preload(next);
        // The plan (from the engine's log): expect the mix within the last ~45 s; wait for the transition.
        double clockRateMid = 0;
        int64_t posAtSwitch = -1;
        const bool switched = waitFor([&] {
            if (engine.currentTag() == 2 && posAtSwitch < 0) posAtSwitch = engine.positionMs();
            return engine.currentTag() == 2;
        }, 50000);
        CHECK(switched);
        Sleep(3000);
        clockRateMid = engine.clock().rate;
        waitFor([] { return false; }, 22000);
        uint32_t rate = 0;
        uint64_t gaps = 0;
        const auto heard = tap.take(rate, gaps);
        {
            std::lock_guard lock(ev.m);
            std::printf("  automix: switched %s, B at %lld ms then, clock rate 3 s later %.4f, %zu samples heard (%llu lost), onEnded",
                        switched ? "yes" : "no", static_cast<long long>(posAtSwitch), clockRateMid, heard.size(),
                        static_cast<unsigned long long>(gaps));
            for (auto& e : ev.ended) std::printf(" (%llu,%llu)", static_cast<unsigned long long>(e.first), static_cast<unsigned long long>(e.second));
            std::printf("\n");
            CHECK(!ev.ended.empty() && is(ev.ended.front(), 1, 2));
        }
        CHECK(posAtSwitch >= 0 && posAtSwitch < 3000);                   // B started at its first downbeat (0.18 s)
        CHECK(std::abs(clockRateMid - 124.0 / 128) < 0.002);            // B runs at A's tempo
        CHECK(gaps == 0);
        if (rate && !heard.empty()) {
            // Over the stitched output: each song's markers (rough onsets, then the matched filter), B's against the
            // nearest of A's where both sound (the overlap).
            // A rough onset of the other song's burst has no burst of this pitch: dropped (its level under 0.005, 2 % of
            // a full-level burst; a song's own bursts stay above that over all but the overlap's first / last beat).
            auto refine = [&](const std::vector<double>& v, double hz) {
                std::vector<double> kept;
                for (double t : v) {
                    double level = 0;
                    const double at = hannClickAt(heard, rate, hz, t, 0.015, level);
                    if (level > 0.005 && (kept.empty() || at - kept.back() > 0.1)) kept.push_back(at);
                }
                return kept;
            };
            const auto ta = refine(markerOnsets(heard, rate, a.clickHz, 0.15, 0.002), a.clickHz);
            const auto tb = refine(markerOnsets(heard, rate, b.clickHz, 0.15, 0.002), b.clickHz);
            // The overlap: from B's first burst on, 15 s (the plan's 8 bars at 124 BPM are 15.5 s; after them only B
            // sounds, and its kicks leak into the other pitch's filter).
            const double from = tb.empty() ? 0 : tb.front() - 0.01;
            const Alignment al = align(ta, tb, from, from + 15.0);
            if (std::getenv("AUTOMIX_VERBOSE")) {
                std::printf("    A markers:");
                for (double t : ta) std::printf(" %.3f", t);
                std::printf("\n    B markers:");
                for (double t : tb) std::printf(" %.3f", t);
                std::printf("\n");
            }
            std::printf("  heard mix: %zu A markers, %zu B markers, %d aligned pairs, mean %.2f ms (bias %+.2f), max %.2f ms\n",
                        ta.size(), tb.size(), al.count, al.meanMs, al.biasMs, al.maxMs);
            CHECK(al.count >= 20);
            CHECK(al.meanMs < 3 && al.maxMs < 8);
            if (!g_out.empty()) writeWavFloat(g_out / "engine-automix-heard.wav", heard, rate, 1);
        }
        engine.stop();
    }
    // 2. A crossfade (4 s) into a 1.5 s song with nothing after it: the outgoing song keeps fading, then onEnded(B, 0).
    {
        auto tone = [&](double hz, double sec, double level) {
            std::vector<float> v(static_cast<size_t>(sec * R) * 2);
            for (size_t i = 0; i < v.size() / 2; ++i) v[2 * i] = v[2 * i + 1] = static_cast<float>(level * std::sin(2 * kPi * hz * i / R));
            return v;
        };
        const fs::path fa = dir / L"xfade-a.wav", fb = dir / L"xfade-b.wav", fz = dir / L"xfade-empty.wav";
        writeWav16(fa, tone(440, 8, 0.5), R, 2);
        writeWav16(fb, tone(660, 1.5, 0.5), R, 2);
        writeWav16(fz, {}, R, 2);
        {
            Events ev;
            AudioEngine engine(eventsInto(ev));
            engine.setVolume(0.f);
            Tap tap(engine);
            engine.open(fileSource(fa, 1, 8000), 2000);
            StreamSource nb = fileSource(fb, 2, 1500);
            nb.crossfadeMs = 4000;
            engine.preload(nb);
            const bool ended = waitFor([&] {
                std::lock_guard lock(ev.m);
                return ev.ended.size() >= 2;
            }, 15000);
            Sleep(300);
            uint32_t rate = 0;
            uint64_t gaps = 0;
            const auto heard = tap.take(rate, gaps);
            // The 440 Hz part's envelope (1 ms peaks): its largest drop between neighbouring milliseconds.
            double worst = 0;
            if (rate) {
                const auto env440 = [&] {
                    const double w = 2 * kPi * 440 / rate, q = 8, alpha = std::sin(w) / (2 * q), a0 = 1 + alpha;
                    double z1 = 0, z2 = 0;
                    std::vector<float> y(heard.size());
                    for (size_t i = 0; i < heard.size(); ++i) {
                        const double o = alpha / a0 * heard[i] + z1;
                        z1 = -(-2 * std::cos(w) / a0) * o + z2;
                        z2 = -alpha / a0 * heard[i] - (1 - alpha) / a0 * o;
                        y[i] = static_cast<float>(o);
                    }
                    const size_t hop = rate / 100;   // 10 ms
                    std::vector<float> env(y.size() / hop);
                    for (size_t k = 0; k < env.size(); ++k)
                        for (size_t i = k * hop; i < (k + 1) * hop; ++i) env[k] = std::max(env[k], std::fabs(y[i]));
                    return env;
                }();
                for (size_t k = 1; k < env440.size(); ++k)
                    if (env440[k - 1] > 0.05) worst = std::max(worst, 20.0 * std::log10(static_cast<double>(env440[k - 1]) / std::max(1e-6f, env440[k])));
                if (!g_out.empty()) writeWavFloat(g_out / "engine-xfade-short.wav", heard, rate, 1);
            }
            std::lock_guard lock(ev.m);
            std::printf("  crossfade into a 1.5 s song: onEnded");
            for (auto& e : ev.ended) std::printf(" (%llu,%llu)", static_cast<unsigned long long>(e.first), static_cast<unsigned long long>(e.second));
            std::printf("; the outgoing song's steepest drop %.1f dB in 10 ms\n", worst);
            CHECK(ended && ev.ended.size() == 2 && is(ev.ended[0], 1, 2) &&
                  is(ev.ended[1], 2, 0));
            CHECK(worst < 6);   // it fades (an equal-power curve over seconds), it isn't cut
            // The outgoing song's fade still had ~2.5 s to go when the incoming one ended: the end waits for it.
            if (ev.endedAt.size() == 2) CHECK(ev.endedAt[1] - ev.endedAt[0] > 2000);
        }
        {   // Into a song that decodes to nothing: no crossfade (A plays out), then onEnded(A, B), onEnded(B, 0).
            Events ev;
            AudioEngine engine(eventsInto(ev));
            engine.setVolume(0.f);
            engine.open(fileSource(fa, 1, 8000), 4000);
            StreamSource nz = fileSource(fz, 2, 0);
            nz.crossfadeMs = 3000;
            engine.preload(nz);
            const DWORD t0 = GetTickCount();
            const bool ended = waitFor([&] {
                std::lock_guard lock(ev.m);
                return !ev.ended.empty() && ev.ended.back().second == 0;
            }, 12000);
            const DWORD took = GetTickCount() - t0;
            Sleep(300);
            std::lock_guard lock(ev.m);
            std::printf("  crossfade into an empty song: onEnded");
            for (auto& e : ev.ended) std::printf(" (%llu,%llu)", static_cast<unsigned long long>(e.first), static_cast<unsigned long long>(e.second));
            std::printf(" after %lu ms\n", took);
            CHECK(ended && ev.ended.size() == 2 && is(ev.ended[0], 1, 2) &&
                  is(ev.ended[1], 2, 0));
            CHECK(took > 3700);   // A's last 4 s played out (no 3 s fade cut short)
        }
    }
    // 3. Mixes cut short, 1.5 s into the overlap: a speed change releases it (over within ~0.3 s; B then plays at that
    //    speed times what is left of its tempo ramp), a seek and an open end it at once. The events stay A -> B.
    {
        Song a;
        a.bpm = 124, a.firstDownbeat = 0.42, a.length = 75, a.seed = 21;
        Song b;
        b.bpm = 128, b.firstDownbeat = 0.18, b.length = 60, b.clickHz = 2500, b.bassBase = 49, b.seed = 22;
        const fs::path fa = dir / L"cut-a.wav", fb = dir / L"cut-b.wav";
        writeWav16(fa, render(a, R, 2), R, 2);
        writeWav16(fb, render(b, R, 2), R, 2);
        enum class Cut { Speed, Seek, Open };
        for (Cut cut : {Cut::Speed, Cut::Seek, Cut::Open}) {
            Events ev;
            AudioEngine engine(eventsInto(ev));
            engine.setVolume(0.f);
            StreamSource first = fileSource(fa, 1, 75000);
            first.transition = Transition::AutoMix;
            engine.open(first, 44000);
            StreamSource next = fileSource(fb, 2, 60000);
            next.crossfadeMs = 6000;
            next.transition = Transition::AutoMix;
            waitFor([&] { return engine.state() == State::Playing; }, 5000);
            engine.preload(next);
            const bool mixing = waitFor([&] { return engine.automixing(); }, 40000);
            Sleep(1500);
            const bool still = engine.automixing();
            const char* what = cut == Cut::Speed ? "speed 1.25x" : cut == Cut::Seek ? "seek to 20 s" : "another song opened";
            if (cut == Cut::Speed) engine.setSpeed(1.25f);
            else if (cut == Cut::Seek) engine.seek(20000);
            else engine.open(fileSource(fa, 3, 75000), 10000);
            const DWORD t0 = GetTickCount();
            const bool over = waitFor([&] { return !engine.automixing(); }, 3000);
            const DWORD took = GetTickCount() - t0;
            Sleep(1500);
            const uint64_t tag = engine.currentTag();
            const int64_t pos = engine.positionMs();
            const double clockRate = engine.clock().rate;
            const State state = engine.state();
            std::lock_guard lock(ev.m);
            std::printf("  mix cut by %s: mixing %s, over after %lu ms, then track %llu at %lld ms, clock %.4f, onEnded",
                        what, mixing && still ? "yes" : "no", took, static_cast<unsigned long long>(tag),
                        static_cast<long long>(pos), clockRate);
            for (auto& e : ev.ended) std::printf(" (%llu,%llu)", static_cast<unsigned long long>(e.first), static_cast<unsigned long long>(e.second));
            std::printf(", %zu error(s)\n", ev.errors.size());
            CHECK(mixing && still);
            CHECK(over && took < 800);
            CHECK(state == State::Playing && ev.errors.empty());
            CHECK(ev.ended.size() == 1 && is(ev.ended[0], 1, 2));
            if (cut == Cut::Speed) {
                CHECK(tag == 2);
                CHECK(clockRate > 1.25 * 124.0 / 128 - 0.005 && clockRate < 1.255);
            } else if (cut == Cut::Seek) {
                CHECK(tag == 2 && std::abs(pos - 21500) < 1000);
                CHECK(std::abs(clockRate - 1.0) < 0.005);   // a fade boundary: the tempo back to 1
            } else {
                CHECK(tag == 3 && std::abs(pos - 11500) < 1000);
                CHECK(std::abs(clockRate - 1.0) < 0.005);
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> sections;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) g_out = argv[++i];
        else sections.push_back(a);
    }
    if (!g_out.empty()) fs::create_directories(g_out);
    // `songs <dir>`: writes the listen-test songs (16-bit 44.1 kHz stereo WAVs) for the app (SHADETUBE_PLAY_FILES with
    // the transition set to AutoMix; DEVELOPMENT.md 3.80): 124 -> 128 BPM mixes, 128 -> 174 BPM doesn't (tempos too far
    // apart), 174 BPM -> a pad doesn't (no beat).
    if (sections.size() == 2 && sections[0] == "songs") {
        const fs::path dir = sections[1];
        fs::create_directories(dir);
        Song a;
        a.bpm = 124, a.length = 60, a.firstDownbeat = 0.3, a.drumsFrom = 4, a.seed = 31;
        Song b;
        b.bpm = 128, b.length = 55, b.firstDownbeat = 0.7, b.soundFrom = 0.8, b.speechFrom = 0.8, b.speechTo = 5,
        b.drumsFrom = 5.5, b.clickHz = 1500, b.bassBase = 65.4, b.seed = 32;
        Song c;
        c.bpm = 174, c.length = 45, c.firstDownbeat = 0.2, c.clickHz = 2000, c.bassBase = 49, c.seed = 33;
        Song d;
        d.bpm = 100, d.length = 30, d.drumsFrom = 1e9, d.seed = 34;   // a pad alone
        const std::pair<const char*, Song*> songs[] = {
            {"1 Outgoing 124 BPM.wav", &a}, {"2 Incoming 128 BPM.wav", &b}, {"3 Fast 174 BPM.wav", &c}, {"4 Pad.wav", &d}};
        for (auto& [name, s] : songs) {
            writeWav16(dir / name, render(*s, 44100, 2), 44100, 2);
            std::printf("wrote %s\n", (dir / name).string().c_str());
        }
        return 0;
    }
    auto want = [&](const char* s) {
        if (sections.empty()) return std::string(s) != "engine";
        return std::find(sections.begin(), sections.end(), s) != sections.end();
    };
    if (want("grids")) sectionGrids();
    if (want("plans")) sectionPlans();
    if (want("mixer")) sectionMixer();
    if (want("render")) sectionRender();
    if (want("engine")) {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / (L"st-automix-" + std::to_wstring(GetCurrentProcessId()));
        fs::create_directories(dir);
        sectionEngine(dir);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::printf("\n%s (%d failure%s)\n", g_failures ? "FAILED" : "PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
