// Developer test for the headphone crossfeed (audio/Crossfeed; offline, no audio device, deterministic):
//   1. Presets: ids round-trip, the published corners / feed levels, more crossfeed from Hafif to Güçlü; the cross and
//      direct levels in the bass equal libbs2b's (its init() formulas, normalised as it does), the corner is -3 dB.
//   2. Centre: a mono signal (sines, noise, through a preset switch) comes out bit for bit; L + R is kept for any signal.
//   3. Hard-left sine at 100 Hz / 1 kHz / 5 kHz, every preset, 44.1 and 48 kHz: the right channel gets the analytic cross
//      response (and the left the direct one) within 0.02 dB, and stays within 0.5 dB of the analog prototype.
//   4. Delay: the right channel's phase delay at 100 Hz and the impulse response's centroid (group delay at DC) match the
//      design, 1 / (2π·fc) (227 µs at 700 Hz, 245 µs at 650 Hz).
//   5. Float safety: silence stays exactly 0, full-scale noise stays finite and bounded, the tail after it reaches exactly
//      0, no subnormal output anywhere, a NaN block doesn't stick.
//   6. Ramps: switching on, between presets (also mid-ramp) and off adds no step: the output's second difference stays
//      within 1e-3 of the steady one (an instant switch is caught by the same measure), and 20 ms later the output is
//      the new preset's.
//   7. Sample rates 22.05 .. 384 kHz keep the -3 dB corner (analytic and measured), the bass and mid feed don't move with
//      the rate, and reconfiguring mid-stream (exclusive mode) follows the new rate.
//   8. Other channel counts pass untouched; cost per frame.
//   engine (needs an audio device; not in the default run; Linux: SHADETUBE_AUDIO_BACKEND=null) the real AudioEngine
//          playing a generated hard-left WAV at volume 0 (digital silence out) while the crossfeed is switched every
//          150 ms, the speed changed and a seek made: no error, it keeps playing, positions move on at the speed, and the
//          waveform tap still reads the track's mono mix (the tap is before the crossfeed, which keeps L + R anyway).
//   crossfeed_test [engine] [--wav <folder>]   --wav also writes every preset's impulse responses at 44.1 / 48 kHz as
//                                             float WAVs (left: direct path, right: cross path of a hard-left impulse)
#include "audio/AudioEngine.h"
#include "audio/Crossfeed.h"

#include "../common/TestPlatform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <numbers>
#include <random>
#include <string>
#include <vector>

using namespace st::audio;

namespace {

int g_failures = 0;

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
constexpr CrossfeedPreset kPresets[] = {CrossfeedPreset::Light, CrossfeedPreset::Medium, CrossfeedPreset::Strong};

double db(double x) { return 20 * std::log10(x); }

// Runs a fresh crossfeed over a stereo buffer in engine-sized blocks (10 ms).
std::vector<float> run(CrossfeedPreset p, std::vector<float> buf, uint32_t rate) {
    Crossfeed cf;
    cf.configure(rate, 2);
    cf.setPreset(p);
    cf.reset();   // straight at the preset (no ramp)
    const size_t frames = buf.size() / 2, block = rate / 100;
    for (size_t f = 0; f < frames; f += block) cf.process(buf.data() + f * 2, std::min(block, frames - f));
    return buf;
}

// A hard-left sine (right channel silent).
std::vector<float> hardLeft(double freq, uint32_t rate, size_t frames, float amp = 0.5f) {
    std::vector<float> v(frames * 2, 0.f);
    for (size_t i = 0; i < frames; ++i) v[i * 2] = amp * static_cast<float>(std::sin(2 * kPi * freq * double(i) / rate));
    return v;
}

// One channel's component at `freq` (single-bin DFT over whole periods after `skip` frames): amplitude and phase.
std::complex<double> component(const std::vector<float>& buf, int ch, double freq, uint32_t rate, size_t skip) {
    const size_t frames = buf.size() / 2;
    const double period = rate / freq;
    const size_t periods = static_cast<size_t>((frames - skip) / period);
    const size_t n = static_cast<size_t>(std::floor(periods * period));
    std::complex<double> acc = 0;
    for (size_t i = 0; i < n; ++i) {
        const size_t k = skip + i;
        acc += double(buf[k * 2 + ch]) * std::polar(1.0, -2 * kPi * freq * double(k) / rate);
    }
    // A sine A·sin(ωk) correlates to (A/2)·(-j)·e^{0}; normalise so a sine of amplitude A and phase 0 gives A.
    return acc * std::complex<double>(0, 2.0 / static_cast<double>(n));
}

// libbs2b's init(): its low-pass gain and high-boost gain for a feed level, normalised by its output gain. Returns the
// cross and direct levels at DC.
void bs2bBass(double feedDb, double& cross, double& direct) {
    const double gbLo = feedDb * -5.0 / 6.0 - 3.0, gbHi = feedDb / 6.0 - 3.0;
    const double gLo = std::pow(10, gbLo / 20.0), gHi = 1.0 - std::pow(10, gbHi / 20.0);
    const double gain = 1.0 / (1.0 - gHi + gLo);
    cross = gLo * gain;
    direct = (1.0 - gHi) * gain;
}

const char* presetName(CrossfeedPreset p) { return crossfeedId(p); }

void testPresets() {
    std::printf("presets\n");
    for (auto p : {CrossfeedPreset::Off, CrossfeedPreset::Light, CrossfeedPreset::Medium, CrossfeedPreset::Strong})
        CHECK(crossfeedFromId(crossfeedId(p)) == p);
    CHECK(crossfeedFromId("") == CrossfeedPreset::Off);
    CHECK(crossfeedFromId("loud") == CrossfeedPreset::Off);
    CHECK(crossfeedParams(CrossfeedPreset::Light).cutHz == 650 && crossfeedParams(CrossfeedPreset::Light).feedDb == 9.5);
    CHECK(crossfeedParams(CrossfeedPreset::Medium).cutHz == 700 && crossfeedParams(CrossfeedPreset::Medium).feedDb == 6.0);
    CHECK(crossfeedParams(CrossfeedPreset::Strong).cutHz == 700 && crossfeedParams(CrossfeedPreset::Strong).feedDb == 4.5);
    CHECK(std::abs(crossfeedCross(CrossfeedPreset::Off, 100, 48000)) == 0);
    CHECK(crossfeedDirect(CrossfeedPreset::Off, 100, 48000) == 1.0);
    // Hafif < Orta < Güçlü in how much crosses over.
    const double l = std::abs(crossfeedCross(CrossfeedPreset::Light, 20, 48000));
    const double m = std::abs(crossfeedCross(CrossfeedPreset::Medium, 20, 48000));
    const double s = std::abs(crossfeedCross(CrossfeedPreset::Strong, 20, 48000));
    CHECK(l < m && m < s);
    for (auto p : kPresets) {
        const CrossfeedParams c = crossfeedParams(p);
        double bsCross = 0, bsDirect = 0;
        bs2bBass(c.feedDb, bsCross, bsDirect);
        const double x = std::abs(crossfeedCross(p, 1, 48000)), d = std::abs(crossfeedDirect(p, 1, 48000));
        std::printf("  %-6s  bass: cross %.2f dB (bs2b %.2f), direct %.2f dB (bs2b %.2f), difference %.2f dB\n", presetName(p),
                    db(x), db(bsCross), db(d), db(bsDirect), db(d / x));
        CHECK(std::fabs(db(x) - db(bsCross)) < 0.01);
        CHECK(std::fabs(db(d) - db(bsDirect)) < 0.01);
        CHECK(std::fabs(db(d / x) - c.feedDb) < 0.01);
        for (const double rate : {44100.0, 48000.0, 96000.0}) {
            const double g = std::abs(crossfeedCross(p, 0, rate));
            CHECK(std::fabs(db(std::abs(crossfeedCross(p, c.cutHz, rate)) / g) + 3.0103) < 0.001);
        }
    }
}

void testCentre() {
    std::printf("centre (mono) and L + R\n");
    const uint32_t rate = 48000;
    const size_t frames = rate;   // 1 s
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> u(-1.f, 1.f);
    std::vector<float> noise(frames * 2);
    for (size_t i = 0; i < frames; ++i) noise[i * 2] = noise[i * 2 + 1] = u(rng);
    for (auto p : kPresets) {
        bool exact = true;
        for (const double f : {100.0, 1000.0, 5000.0}) {
            std::vector<float> in(frames * 2);
            for (size_t i = 0; i < frames; ++i) in[i * 2] = in[i * 2 + 1] = 0.7f * static_cast<float>(std::sin(2 * kPi * f * double(i) / rate));
            exact = exact && run(p, in, rate) == in;
        }
        exact = exact && run(p, noise, rate) == noise;
        std::printf("  %-6s  mono sines and noise unchanged: %s\n", presetName(p), exact ? "bit for bit" : "NO");
        CHECK(exact);
    }
    {   // through switches: Off -> Strong -> Light -> Off, mid-ramp too
        Crossfeed cf;
        cf.configure(rate, 2);
        std::vector<float> buf = noise;
        const size_t block = 480;
        for (size_t f = 0, b = 0; f < frames; f += block, ++b) {
            if (b == 10) cf.setPreset(CrossfeedPreset::Strong);
            if (b == 11) cf.setPreset(CrossfeedPreset::Light);
            if (b == 40) cf.setPreset(CrossfeedPreset::Off);
            cf.process(buf.data() + f * 2, std::min(block, frames - f));
        }
        CHECK(buf == noise);
    }
    {   // any stereo signal: L + R is kept (to float rounding)
        std::vector<float> st(frames * 2);
        for (auto& v : st) v = u(rng);
        const std::vector<float> out = run(CrossfeedPreset::Strong, st, rate);
        double worst = 0;
        for (size_t i = 0; i < frames; ++i)
            worst = std::max(worst, std::fabs((double(out[i * 2]) + out[i * 2 + 1]) - (double(st[i * 2]) + st[i * 2 + 1])));
        std::printf("  L + R before / after, largest difference: %.2e\n", worst);
        CHECK(worst < 1e-6);
    }
}

void testHardLeft() {
    std::printf("hard-left sine: the right channel's feed\n");
    std::printf("  preset  rate    freq   right (meas / analytic / analog)       left (meas / analytic)\n");
    for (const uint32_t rate : {44100u, 48000u}) {
        for (auto p : kPresets) {
            const CrossfeedParams c = crossfeedParams(p);
            const double g = crossfeedLevel(c.feedDb);
            for (const double f : {100.0, 1000.0, 5000.0}) {
                const size_t frames = rate;   // 1 s, the first 50 ms skipped
                const std::vector<float> out = run(p, hardLeft(f, rate, frames), rate);
                const double r = std::abs(component(out, 1, f, rate, rate / 20)) / 0.5;
                const double l = std::abs(component(out, 0, f, rate, rate / 20)) / 0.5;
                const double ra = std::abs(crossfeedCross(p, f, rate)), la = std::abs(crossfeedDirect(p, f, rate));
                const double analog = g / std::sqrt(1 + (f / c.cutHz) * (f / c.cutHz));
                std::printf("  %-6s  %5u  %5.0f  %7.2f / %7.2f / %7.2f dB   %7.2f / %7.2f dB\n", presetName(p), rate, f, db(r), db(ra),
                            db(analog), db(l), db(la));
                CHECK(std::fabs(db(r) - db(ra)) < 0.02);
                CHECK(std::fabs(db(l) - db(la)) < 0.02);
                CHECK(std::fabs(db(ra) - db(analog)) < 0.5);
            }
        }
    }
}

void testDelay() {
    std::printf("delay of the cross path\n");
    const uint32_t rate = 48000;
    for (auto p : kPresets) {
        const CrossfeedParams c = crossfeedParams(p);
        const double design = 1.0 / (2 * kPi * c.cutHz);
        // Phase delay at 100 Hz, measured: the right channel's phase against the left input's.
        const double f = 100;
        const std::vector<float> in = hardLeft(f, rate, rate);
        const std::vector<float> out = run(p, in, rate);
        const std::complex<double> x = component(out, 1, f, rate, rate / 20) / component(in, 0, f, rate, rate / 20);
        const double measured = -std::arg(x) / (2 * kPi * f);
        const double analytic = -std::arg(crossfeedCross(p, f, rate)) / (2 * kPi * f);
        // Group delay at DC: the centroid of the cross path's impulse response.
        std::vector<float> imp(size_t(rate) * 2, 0.f);
        imp[0] = 1.f;
        const std::vector<float> h = run(p, imp, rate);
        double sum = 0, moment = 0;
        for (size_t i = 0; i < h.size() / 2; ++i) {
            sum += h[i * 2 + 1];
            moment += double(i) * h[i * 2 + 1];
        }
        const double centroid = moment / sum / rate;
        std::printf("  %-6s  design %.1f us; 100 Hz phase delay %.1f us (analytic %.1f); impulse centroid %.1f us (analytic %.1f)\n",
                    presetName(p), design * 1e6, measured * 1e6, analytic * 1e6, centroid * 1e6, crossfeedDelay(p, 0, rate) * 1e6);
        CHECK(std::fabs(measured - analytic) < 0.5e-6);
        CHECK(std::fabs(centroid - crossfeedDelay(p, 0, rate)) < 0.5e-6);
        CHECK(std::fabs(crossfeedDelay(p, 0, rate) - design) < design * 0.005);
        CHECK(measured > 200e-6 && measured < 260e-6);   // about a loudspeaker's interaural delay at 30°
    }
}

bool anySubnormal(const std::vector<float>& v) {
    return std::any_of(v.begin(), v.end(), [](float x) { return std::fpclassify(x) == FP_SUBNORMAL; });
}
bool allFinite(const std::vector<float>& v) {
    return std::all_of(v.begin(), v.end(), [](float x) { return std::isfinite(x); });
}

void testFloatSafety() {
    std::printf("float safety\n");
    for (const uint32_t rate : {44100u, 192000u}) {
        for (auto p : kPresets) {
            const double g = crossfeedLevel(crossfeedParams(p).feedDb);
            // 2 s of silence.
            const std::vector<float> quiet = run(p, std::vector<float>(size_t(rate) * 4, 0.f), rate);
            const bool silent = std::all_of(quiet.begin(), quiet.end(), [](float x) { return x == 0.f; });
            // 2 s of full-scale noise (independent channels), then 2 s of silence, through one instance.
            std::mt19937 rng(11);
            std::uniform_real_distribution<float> u(-1.f, 1.f);
            std::vector<float> buf(size_t(rate) * 8, 0.f);
            for (size_t i = 0; i < size_t(rate) * 4; ++i) buf[i] = u(rng);
            const std::vector<float> out = run(p, buf, rate);
            float peak = 0;
            for (float x : out) peak = std::max(peak, std::fabs(x));
            // Where the output became exactly 0 for good after the noise.
            size_t lastNonZero = 0;
            for (size_t i = 0; i < out.size(); ++i)
                if (out[i] != 0.f) lastNonZero = i;
            const double settleMs = (double(lastNonZero / 2) - 2.0 * rate) * 1000.0 / rate;
            std::printf("  %-6s %6u Hz: silence %s, noise peak %.3f (bound %.3f), exactly 0 %.1f ms after it, subnormals %s\n",
                        presetName(p), rate, silent ? "stays 0" : "NOT 0", peak, 1 + 2 * g, settleMs,
                        anySubnormal(quiet) || anySubnormal(out) ? "YES" : "none");
            CHECK(silent);
            CHECK(allFinite(out));
            CHECK(peak <= 1 + 2 * g + 1e-6);
            CHECK(settleMs < 50);
            CHECK(!anySubnormal(quiet) && !anySubnormal(out));
        }
    }
    {   // A NaN that came in is gone after its block.
        Crossfeed cf;
        cf.configure(48000, 2);
        cf.setPreset(CrossfeedPreset::Strong);
        std::vector<float> a = hardLeft(440, 48000, 480);
        a[100] = std::numeric_limits<float>::quiet_NaN();
        cf.process(a.data(), 480);
        std::vector<float> b = hardLeft(440, 48000, 480);
        cf.process(b.data(), 480);
        CHECK(allFinite(b));
    }
    {   // Subnormal input in, nothing subnormal created from it on the other channel.
        Crossfeed cf;
        cf.configure(48000, 2);
        cf.setPreset(CrossfeedPreset::Strong);
        cf.reset();
        std::vector<float> v(48000 * 2, 0.f);
        for (size_t i = 0; i < 48000; ++i) v[i * 2] = 1e-39f;   // left only, subnormal
        cf.process(v.data(), 48000);
        bool rightClean = true;
        for (size_t i = 0; i < 48000; ++i) rightClean = rightClean && std::fpclassify(v[i * 2 + 1]) != FP_SUBNORMAL;
        CHECK(rightClean);
    }
}

// The largest |second difference| of either channel over [from, to) frames.
double maxCurvature(const std::vector<float>& v, size_t from, size_t to) {
    double m = 0;
    for (size_t i = std::max<size_t>(from, 2); i < to; ++i)
        for (int c = 0; c < 2; ++c) m = std::max(m, std::fabs(double(v[i * 2 + c]) - 2.0 * v[(i - 1) * 2 + c] + v[(i - 2) * 2 + c]));
    return m;
}

void testRamps() {
    std::printf("ramps (switching while playing)\n");
    const uint32_t rate = 48000;
    const size_t frames = rate, block = 480;   // 1 s in 10 ms blocks
    // A wide stereo signal: a 150 Hz sine on the left, 230 Hz on the right.
    std::vector<float> in(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        in[i * 2] = 0.8f * static_cast<float>(std::sin(2 * kPi * 150 * double(i) / rate));
        in[i * 2 + 1] = 0.6f * static_cast<float>(std::sin(2 * kPi * 230 * double(i) / rate));
    }
    double steady = maxCurvature(in, 0, frames);
    for (auto p : kPresets) steady = std::max(steady, maxCurvature(run(p, in, rate), 0, frames));
    // Switches at block boundaries (b * 10 ms), including one in the middle of a ramp (b 41: 10 ms into the last one).
    struct Switch {
        size_t block;
        CrossfeedPreset to;
    };
    const Switch plan[] = {{20, CrossfeedPreset::Light}, {40, CrossfeedPreset::Strong}, {41, CrossfeedPreset::Medium},
                           {60, CrossfeedPreset::Off}, {61, CrossfeedPreset::Strong}, {80, CrossfeedPreset::Off}};
    auto play = [&](bool instant) {
        Crossfeed cf;
        cf.configure(rate, 2);
        std::vector<float> buf = in;
        for (size_t f = 0, b = 0; f < frames; f += block, ++b) {
            for (const auto& s : plan)
                if (s.block == b) {
                    cf.setPreset(s.to);
                    if (instant) cf.reset();   // jump there: what the ramp avoids
                }
            cf.process(buf.data() + f * 2, std::min(block, frames - f));
        }
        return buf;
    };
    const std::vector<float> ramped = play(false), instant = play(true);
    const double rampedExcess = maxCurvature(ramped, 0, frames) - steady;
    const double instantExcess = maxCurvature(instant, 0, frames) - steady;
    std::printf("  steady second difference %.5f; with ramped switches +%.5f, with instant switches +%.5f\n", steady,
                std::max(0.0, rampedExcess), std::max(0.0, instantExcess));
    CHECK(rampedExcess < 1e-3);
    CHECK(instantExcess > 1e-2);   // the measure does catch a step
    // 20 ms after a switch (and once a mid-ramp switch has finished) the output is the new preset's.
    auto matches = [&](CrossfeedPreset p, size_t fromBlock, size_t toBlock) {
        const std::vector<float> ref = run(p, in, rate);
        double worst = 0;
        for (size_t i = fromBlock * block * 2; i < toBlock * block * 2; ++i) worst = std::max(worst, std::fabs(double(ramped[i]) - ref[i]));
        return worst;
    };
    const double dLight = matches(CrossfeedPreset::Light, 23, 40);   // switched at block 20: from 30 ms on
    const double dMedium = matches(CrossfeedPreset::Medium, 44, 60);   // re-aimed at block 41
    const double dOff = matches(CrossfeedPreset::Off, 83, 100);
    std::printf("  after the ramp, difference from the steady preset: light %.1e, medium %.1e, off %.1e\n", dLight, dMedium, dOff);
    CHECK(dLight < 1e-5);
    CHECK(dMedium < 1e-5);
    CHECK(dOff == 0);
    // The ramp lasts 20 ms: 10 ms after switching on it is still on its way.
    const std::vector<float> light = run(CrossfeedPreset::Light, in, rate);
    double mid = 0;
    for (size_t i = (20 * block + 480) * 2; i < (20 * block + 490) * 2; ++i) mid = std::max(mid, std::fabs(double(ramped[i]) - light[i]));
    CHECK(mid > 1e-3);
}

void testSampleRates() {
    std::printf("sample rates: the corner stays\n");
    for (auto p : kPresets) {
        const CrossfeedParams c = crossfeedParams(p);
        const double ref100 = db(std::abs(crossfeedCross(p, 100, 48000))), ref1k = db(std::abs(crossfeedCross(p, 1000, 48000)));
        for (const uint32_t rate : {22050u, 32000u, 44100u, 48000u, 88200u, 96000u, 176400u, 192000u, 384000u}) {
            const double g = std::abs(crossfeedCross(p, 0, rate));
            const double corner = db(std::abs(crossfeedCross(p, c.cutHz, rate)) / g);
            const std::vector<float> out = run(p, hardLeft(c.cutHz, rate, rate / 2), rate);
            const double measured = db(std::abs(component(out, 1, c.cutHz, rate, rate / 20)) / 0.5 / g);
            const double d100 = db(std::abs(crossfeedCross(p, 100, rate))) - ref100;
            const double d1k = db(std::abs(crossfeedCross(p, 1000, rate))) - ref1k;
            std::printf("  %-6s %6u Hz: at %.0f Hz %.3f dB (measured %.3f); 100 Hz %+.3f dB, 1 kHz %+.3f dB vs 48 kHz\n",
                        presetName(p), rate, c.cutHz, corner, measured, d100, d1k);
            CHECK(std::fabs(corner + 3.0103) < 0.001);
            CHECK(std::fabs(measured + 3.0103) < 0.02);
            CHECK(std::fabs(d100) < 0.01);
            CHECK(std::fabs(d1k) < 0.1);
        }
    }
    {   // The device reopens at another rate (exclusive mode): the same instance follows it.
        Crossfeed cf;
        cf.configure(48000, 2);
        cf.setPreset(CrossfeedPreset::Medium);
        std::vector<float> a = hardLeft(700, 48000, 4800);
        cf.process(a.data(), 4800);
        cf.configure(96000, 2);
        std::vector<float> b = hardLeft(700, 96000, 96000);
        for (size_t f = 0; f < 96000; f += 960) cf.process(b.data() + f * 2, 960);
        const double g = crossfeedLevel(6.0);
        const double measured = db(std::abs(component(b, 1, 700, 96000, 4800)) / 0.5 / g);
        CHECK(std::fabs(measured + 3.0103) < 0.02);
    }
}

void testChannels() {
    std::printf("other channel counts, cost\n");
    for (const uint32_t ch : {1u, 6u}) {
        Crossfeed cf;
        cf.configure(48000, ch);
        cf.setPreset(CrossfeedPreset::Strong);
        std::vector<float> v(4800 * ch);
        for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(std::sin(0.01 * double(i)));
        const std::vector<float> before = v;
        cf.process(v.data(), 4800);
        CHECK(!cf.active());
        CHECK(v == before);
    }
    {   // Off and settled: nothing is touched, not even -0.
        Crossfeed cf;
        cf.configure(48000, 2);
        CHECK(!cf.active());
        std::vector<float> v = hardLeft(1000, 48000, 4800);
        const std::vector<float> before = v;
        cf.process(v.data(), 4800);
        CHECK(std::memcmp(v.data(), before.data(), v.size() * sizeof(float)) == 0);
    }
    {
        const uint32_t rate = 48000;
        std::vector<float> v(size_t(rate) * 20);   // 10 s
        std::mt19937 rng(3);
        std::uniform_real_distribution<float> u(-1.f, 1.f);
        for (auto& x : v) x = u(rng);
        Crossfeed cf;
        cf.configure(rate, 2);
        cf.setPreset(CrossfeedPreset::Strong);
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t f = 0; f < v.size() / 2; f += 480) cf.process(v.data() + f * 2, 480);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / (v.size() / 2);
        std::printf("  %.1f ns per stereo frame (%.4f %% of one core at 48 kHz)\n", ns, ns * rate / 1e9 * 100);
        CHECK(ns < 1000);
    }
}

// Float WAV (WAVE_FORMAT_IEEE_FLOAT), stereo.
void writeWav(const std::filesystem::path& path, const std::vector<float>& data, uint32_t rate) {
    std::ofstream f(path, std::ios::binary);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const uint32_t bytes = static_cast<uint32_t>(data.size() * sizeof(float));
    f.write("RIFF", 4);
    u32(36 + bytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(3);
    u16(2);
    u32(rate);
    u32(rate * 8);
    u16(8);
    u16(32);
    f.write("data", 4);
    u32(bytes);
    f.write(reinterpret_cast<const char*>(data.data()), bytes);
}

void writeImpulses(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    for (const uint32_t rate : {44100u, 48000u})
        for (auto p : kPresets) {
            std::vector<float> imp(16384 * 2, 0.f);
            imp[0] = 1.f;
            const auto name = std::string("crossfeed_") + presetName(p) + "_" + std::to_string(rate) + ".wav";
            writeWav(dir / name, run(p, imp, rate), rate);
            std::printf("  wrote %s\n", (dir / name).string().c_str());
        }
}

void writeWav16(const std::filesystem::path& path, const std::vector<float>& pcm, uint32_t rate) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    std::vector<int16_t> s(pcm.size());
    for (size_t i = 0; i < pcm.size(); ++i) s[i] = static_cast<int16_t>(std::clamp(pcm[i], -1.f, 1.f) * 32000);
    const uint32_t bytes = static_cast<uint32_t>(s.size() * 2);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4);
    u32(36 + bytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(2);
    u32(rate);
    u32(rate * 4);
    u16(4);
    u16(16);
    f.write("data", 4);
    u32(bytes);
    f.write(reinterpret_cast<const char*>(s.data()), bytes);
}

bool waitFor(const std::function<bool()>& f, DWORD ms) {
    const DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < ms) {
        if (f()) return true;
        Sleep(20);
    }
    return f();
}

void testEngine() {
    std::printf("engine (the real AudioEngine at volume 0)\n");
    const uint32_t rate = 48000;
    const auto dir = std::filesystem::temp_directory_path() / ("st-crossfeed-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const auto path = dir / "hard-left.wav";
    writeWav16(path, hardLeft(440, rate, size_t(rate) * 12), rate);   // 12 s, a 440 Hz sine at 0.5 on the left only
    std::atomic<int> errors{0};
    EngineEvents events;
    events.onError = [&errors](ErrorKind, const std::string& msg, uint64_t) {
        ++errors;
        std::printf("  engine error: %s\n", msg.c_str());
    };
    {
        AudioEngine engine(events);
        engine.setVolume(0.f);   // the device gets digital silence: nothing is heard, the DSP still runs
        engine.setCrossfeed(CrossfeedPreset::Strong);
        StreamSource s;
        s.localPath = path.wstring();
        s.mimeType = "audio/wav";
        s.durationMsHint = 12000;
        s.tag = 7;
        engine.open(s);
        CHECK(waitFor([&] { return engine.state() == State::Playing; }, 5000));
        const int64_t p0 = engine.positionMs();
        for (auto p : {CrossfeedPreset::Light, CrossfeedPreset::Off, CrossfeedPreset::Medium, CrossfeedPreset::Strong,
                       CrossfeedPreset::Off, CrossfeedPreset::Light, CrossfeedPreset::Strong}) {
            engine.setCrossfeed(p);
            Sleep(150);
        }
        const int64_t p1 = engine.positionMs();
        engine.setSpeed(1.5f);
        Sleep(800);
        const int64_t p2 = engine.positionMs();
        engine.setSpeed(1.f);
        engine.seek(2000);
        Sleep(600);
        const int64_t p3 = engine.positionMs();
        std::vector<float> wave(4096);
        AudioEngine::WaveInfo info;
        const bool tapped = engine.waveform(wave.data(), static_cast<int>(wave.size()), &info);
        float peak = 0;
        for (float x : wave) peak = std::max(peak, std::fabs(x));
        std::printf("  presets switched over %lld ms of play; at 1.5x %lld ms in 800 ms; after the seek to 2 s at %lld ms; "
                    "waveform tap peak %.3f (the mono mix of a 0.5 hard-left sine: 0.25) at %u Hz; errors %d\n",
                    static_cast<long long>(p1 - p0), static_cast<long long>(p2 - p1), static_cast<long long>(p3), peak, info.rate,
                    errors.load());
        CHECK(p1 - p0 > 700);
        CHECK(p2 - p1 > 900);   // 1.2 s of track in 0.8 s, minus the output latency
        CHECK(p3 >= 2000 && p3 < 3500);
        CHECK(tapped && std::fabs(peak - 0.25f) < 0.02f);
        CHECK(engine.state() == State::Playing);
        CHECK(errors.load() == 0);
        engine.stop();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    bool engine = false;
    std::string wavDir;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "engine") == 0) engine = true;
        else if (std::strcmp(argv[i], "--wav") == 0 && i + 1 < argc) wavDir = argv[++i];
    }
    testPresets();
    testCentre();
    testHardLeft();
    testDelay();
    testFloatSafety();
    testRamps();
    testSampleRates();
    testChannels();
    if (engine) testEngine();
    if (!wavDir.empty()) writeImpulses(wavDir);
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
