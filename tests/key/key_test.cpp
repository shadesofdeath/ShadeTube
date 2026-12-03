// Developer test for the musical key and energy analysis (audio/Key), the key notation (audio/KeyNotation) and the
// flow order ("Akıllı sırala", app/SmartOrder), offline, on synthetic audio in known keys:
//   notation   names, Camelot / Open Key codes, parsing what tags and people write, compatibility, costs
//   keys       chord progressions with a bass line and a melody (piano / pad / organ timbres) in all 24 keys:
//              I-IV-V-I, I-V-vi-IV, ii-V-I, I-vi-IV-V in major; i-iv-V-i, i-iv-i-V, i-VII-VI-V and i-VI-III-VII
//              (the relative major's own chords: a trap) in minor
//   relative   major vs relative minor on the same notes (C major vs A minor, G major vs E minor ...)
//   robust     drums on top, a noise floor (20 / 10 dB SNR), tuned to 432 Hz and a quarter tone off, 44.1 kHz input,
//              a short 10 s excerpt
//   nokey      white noise, drums alone, silence, a single sine: no key
//   energy     a quiet pad < a ballad < a loud dense dance loop; louder = more
//   file       a generated WAV through tempo::analyzeFile's onAudio hook (decoder, 20 % seek, 11.025 kHz mono)
//   order      the flow order: deterministic, input-order independent, unknown songs at the end in their order,
//              compatible neighbours, BPM half / double aware, the energy curve, the queue's anchor, 5 000 songs timed
//   timing     70 s of audio at 11.025 kHz: the key and the energy
// Prints every signal's truth and estimate and the accuracy (exact, fifth, relative, parallel; MIREX-weighted score).
//   key_test                 every section
//   key_test <section...>    some of them
//   key_test file <path...>  real files: key, confidence, energy, decode and analysis time
#include "app/SmartOrder.h"
#include "audio/Key.h"
#include "audio/KeyNotation.h"
#include "audio/Tempo.h"

#include "../common/TestPlatform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <numbers>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace st::audio;
namespace fs = std::filesystem;
namespace flow = st::app::flow;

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

constexpr uint32_t kSr = tempo::kRate;

// ---- notation -----------------------------------------------------------------------------------------------------

void testNotation() {
    std::printf("notation\n");
    CHECK(key::name(0) == "C" && key::name(21) == "Am" && key::name(13) == "C#m" && key::name(3) == "Eb" && key::name(22) == "Bbm");
    CHECK(key::camelot(0) == "8B" && key::camelot(21) == "8A" && key::camelot(7) == "9B" && key::camelot(16) == "9A");
    CHECK(key::camelot(11) == "1B" && key::camelot(20) == "1A" && key::camelot(5) == "7B" && key::camelot(14) == "7A");
    CHECK(key::musical(21) == "A min" && key::musical(0) == "C maj" && key::musical(6) == "F# maj" && key::musical(18) == "F# min");
    CHECK(key::openKey(0) == "1d" && key::openKey(21) == "1m" && key::openKey(5) == "12d");
    // Every key survives every notation.
    bool roundTrip = true;
    for (int k = 0; k < key::kCount; ++k)
        for (const auto& s : {key::name(k), key::camelot(k), key::musical(k), key::openKey(k)})
            if (key::parse(s) != k) {
                std::printf("  round trip of %d failed at \"%s\" -> %d\n", k, s.c_str(), key::parse(s));
                roundTrip = false;
            }
    CHECK(roundTrip);
    CHECK(key::parse("A minor") == 21 && key::parse("Amin") == 21 && key::parse("a") == 21 && key::parse("A") == 9);
    CHECK(key::parse("08A") == 21 && key::parse(" 8a ") == 21 && key::parse("12B") == 4 && key::parse("1m") == 21);
    CHECK(key::parse("Dbm") == 13 && key::parse("C#m") == 13 && key::parse("E\xE2\x99\xAD") == 3 && key::parse("F\xE2\x99\xAF major") == 6);
    CHECK(key::parse("C:min") == 12 && key::parse("Bb maj") == 10 && key::parse("b flat minor") == 22 && key::parse("G sharp minor") == 20);
    CHECK(key::parse("o") == key::kNone && key::parse("") == key::kNone && key::parse("13A") == key::kNone && key::parse("H") == key::kNone);
    CHECK(key::parse("Am7") == key::kNone && key::parse("8C") == key::kNone && key::parse("Cmajor7") == key::kNone);
    CHECK(key::relative(0) == 21 && key::relative(21) == 0 && key::relative(16) == 7);
    // Compatibility: same, relative, one step with the same letter.
    CHECK(key::compatible(21, 21) && key::compatible(21, 0) && key::compatible(21, 16) && key::compatible(21, 14));
    CHECK(!key::compatible(21, 7) && !key::compatible(0, 12) && !key::compatible(0, 2) && !key::compatible(0, -1));
    CHECK(key::harmonicCost(0, 0) == 0 && key::harmonicCost(0, 7) < key::harmonicCost(0, 2) && key::harmonicCost(0, 2) < key::harmonicCost(0, 6));
    CHECK(key::harmonicCost(0, 21) < key::harmonicCost(0, 16) && key::harmonicCost(0, 12) <= 0.5f);
    CHECK(key::camelotSteps(0, 6) == 6 && key::camelotSteps(11, 6) == 1);
}

// ---- synthesis ----------------------------------------------------------------------------------------------------

std::mt19937 g_rng(4242);
float uniform() {
    static std::uniform_real_distribution<float> d(-1.f, 1.f);
    return d(g_rng);
}

enum class Timbre { Piano, Pad, Organ, Saw };

double hz(double midi, double tuningCents) { return 440.0 * std::pow(2.0, (midi - 69 + tuningCents / 100) / 12); }

// A note with harmonics into b[at .. at + len).
void addNote(std::vector<float>& b, size_t at, size_t len, double midi, float amp, Timbre t, uint32_t sr, double tuning) {
    const double f0 = hz(midi, tuning);
    const int harmonics = t == Timbre::Saw ? 12 : t == Timbre::Organ ? 6 : 8;
    const size_t end = std::min(b.size(), at + len);
    for (int h = 1; h <= harmonics; ++h) {
        const double f = f0 * h;
        if (f > sr * 0.45) break;
        double a = t == Timbre::Organ ? (h == 1 ? 1.0 : h == 2 ? 0.7 : h == 3 ? 0.5 : 0.25 / h)
                   : t == Timbre::Saw ? 1.0 / h
                                      : 1.0 / std::pow(h, 1.4);
        // A rotating phasor and a recursive decay (sin / exp per sample made the Debug build crawl).
        const double w = 2 * std::numbers::pi * f / sr;
        const double cw = std::cos(w), sw = std::sin(w);
        double c = std::cos(h * 0.7), s = std::sin(h * 0.7);
        const double decay = std::exp(-(1.5 + 0.4 * h) / sr);
        double piano = 1;
        const double edge = sr / 20.0;   // 50 ms ramps for the sustained timbres
        const double attack = sr / 200.0;
        float* out = b.data();   // (no checked iterators: the Debug build runs this a few hundred million times)
        for (size_t i = at; i < end; ++i) {
            const double k = static_cast<double>(i - at);
            double env;
            if (t == Timbre::Piano) {
                env = k < attack ? piano * k / attack : piano;
                piano *= decay;
            } else {
                const double tail = static_cast<double>(end - i);
                env = k < edge ? k / edge : tail < edge ? tail / edge : 1.0;
            }
            out[i] += static_cast<float>(amp * a * env * s);
            const double nc = c * cw - s * sw;
            s = s * cw + c * sw;
            c = nc;
        }
    }
}

void addKick(std::vector<float>& b, size_t at, float amp, uint32_t sr) {
    const size_t len = sr / 6;
    double phase = 0;
    for (size_t i = 0; i < len && at + i < b.size(); ++i) {
        const double s = static_cast<double>(i) / sr;
        phase += 2 * std::numbers::pi * (50 + 100 * std::exp(-s * 30)) / sr;
        b[at + i] += static_cast<float>(amp * std::exp(-s * 18) * std::sin(phase));
    }
}

void addHat(std::vector<float>& b, size_t at, float amp, uint32_t sr, size_t lenDiv = 40) {
    const size_t len = sr / lenDiv;
    float prev = 0;
    for (size_t i = 0; i < len && at + i < b.size(); ++i) {
        const float n = uniform();
        const float hp = n - prev;   // crude high-pass
        prev = n;
        b[at + i] += amp * hp * static_cast<float>(std::exp(-static_cast<double>(i) / len * 5));
    }
}

struct Chord {
    int root;    // semitones above the tonic
    int quality; // 0 major, 1 minor, 2 diminished
};
std::vector<int> chordTones(const Chord& c) {
    return {c.root, c.root + (c.quality == 0 ? 4 : 3), c.root + (c.quality == 2 ? 6 : 7)};
}

struct Progression {
    const char* name;
    bool minor;
    std::vector<Chord> chords;
    std::vector<int> lengths;   // bars per chord (1 when empty)
};

const std::vector<Progression>& progressions() {
    static const std::vector<Progression> p = {
        {"I-IV-V-I", false, {{0, 0}, {5, 0}, {7, 0}, {0, 0}}, {}},
        {"I-V-vi-IV", false, {{0, 0}, {7, 0}, {9, 1}, {5, 0}}, {}},
        {"ii-V-I", false, {{2, 1}, {7, 0}, {0, 0}, {0, 0}}, {}},
        {"I-vi-IV-V", false, {{0, 0}, {9, 1}, {5, 0}, {7, 0}}, {}},
        {"i-iv-V-i", true, {{0, 1}, {5, 1}, {7, 0}, {0, 1}}, {}},
        {"i-iv-i-V", true, {{0, 1}, {5, 1}, {0, 1}, {7, 0}}, {}},
        {"i-VII-VI-V", true, {{0, 1}, {10, 0}, {8, 0}, {7, 0}}, {}},
        {"i-VI-III-VII", true, {{0, 1}, {8, 0}, {3, 0}, {10, 0}}, {2, 1, 1, 1}},
    };
    return p;
}

struct SongSpec {
    int tonic = 0;
    const Progression* prog = nullptr;
    Timbre timbre = Timbre::Piano;
    double seconds = 40;
    uint32_t sr = kSr;
    double tuning = 0;      // cents
    bool drums = false;
    double snrDb = -1;      // < 0: no noise
    uint32_t seed = 1;
};

// A song: per bar (2 s) a chord in octave 4, its root in the bass (octave 2), and a melody of eighth notes from the
// scale that favours chord tones and comes home to the tonic at the end of each round.
std::vector<float> render(const SongSpec& s) {
    std::mt19937 rng(s.seed);
    const size_t n = static_cast<size_t>(s.seconds * s.sr);
    std::vector<float> b(n, 0.f);
    const auto& prog = *s.prog;
    static const int kMajor[7] = {0, 2, 4, 5, 7, 9, 11};
    static const int kHarmonicMinor[7] = {0, 2, 3, 5, 7, 8, 11};
    static const int kNaturalMinor[7] = {0, 2, 3, 5, 7, 8, 10};
    const bool harmonic = std::any_of(prog.chords.begin(), prog.chords.end(), [](const Chord& c) { return c.root == 7 && c.quality == 0; });
    const int* scale = !prog.minor ? kMajor : harmonic ? kHarmonicMinor : kNaturalMinor;
    const size_t bar = static_cast<size_t>(2.0 * s.sr);
    std::vector<int> bars;
    for (size_t i = 0; i < prog.chords.size(); ++i)
        for (int k = 0; k < (prog.lengths.empty() ? 1 : prog.lengths[i]); ++k) bars.push_back(static_cast<int>(i));
    const int base = 60 + s.tonic;   // the tonic in octave 4
    size_t at = 0;
    for (size_t bi = 0; at < n; ++bi, at += bar) {
        const int ci = bars[bi % bars.size()];
        const Chord& c = prog.chords[static_cast<size_t>(ci)];
        const auto tones = chordTones(c);
        for (int t : tones) addNote(b, at, bar, base + t - (t >= 7 ? 12 : 0), 0.12f, s.timbre, s.sr, s.tuning);
        addNote(b, at, bar, base - 24 + (c.root >= 7 ? c.root - 12 : c.root), 0.22f, s.timbre == Timbre::Organ ? Timbre::Organ : Timbre::Piano, s.sr, s.tuning);
        addNote(b, at + bar / 2, bar / 2, base - 24 + (c.root >= 7 ? c.root - 12 : c.root), 0.15f, Timbre::Piano, s.sr, s.tuning);
        const bool lastOfRound = bi % bars.size() == bars.size() - 1;
        for (int e = 0; e < 8; ++e) {
            int pc;
            if (lastOfRound && e >= 6) pc = 0;
            else if (rng() % 10 < 6) pc = tones[rng() % 3] % 12;
            else pc = scale[rng() % 7];
            addNote(b, at + e * bar / 8, bar / 8, base + 12 + pc, 0.08f, Timbre::Piano, s.sr, s.tuning);
        }
        if (s.drums)
            for (int q = 0; q < 4; ++q) {
                addKick(b, at + q * bar / 4, 0.5f, s.sr);
                if (q % 2 == 1) addHat(b, at + q * bar / 4, 0.35f, s.sr, 8);
                addHat(b, at + q * bar / 4 + bar / 8, 0.15f, s.sr);
                addHat(b, at + q * bar / 4, 0.12f, s.sr);
            }
    }
    if (s.snrDb >= 0) {
        double sig = 0;
        for (float v : b) sig += static_cast<double>(v) * v;
        sig = std::sqrt(sig / static_cast<double>(n));
        const float amp = static_cast<float>(sig / std::pow(10.0, s.snrDb / 20) * std::sqrt(3.0));
        for (auto& v : b) v += amp * uniform();
    }
    float peak = 0;
    for (float v : b) peak = std::max(peak, std::abs(v));
    if (peak > 0)
        for (auto& v : b) v *= 0.8f / peak;
    return b;
}

// ---- scoring --------------------------------------------------------------------------------------------------------

struct Tally {
    int total = 0, exact = 0, fifth = 0, relative = 0, parallel = 0, none = 0;
    double score() const { return total ? (exact + 0.5 * fifth + 0.3 * relative + 0.2 * parallel) / total : 0; }
} g_tally;

const char* relation(int est, int truth) {
    if (est == truth) return "exact";
    if (est < 0) return "NONE";
    if (key::isMinor(est) == key::isMinor(truth) && key::camelotSteps(est, truth) == 1) return "fifth";
    if (est == key::relative(truth)) return "relative";
    if (key::tonic(est) == key::tonic(truth)) return "parallel";
    return "WRONG";
}

bool report(const std::string& name, int truth, const key::Estimate& e, Tally* local = nullptr) {
    const std::string rel = relation(e.key, truth);
    for (Tally* t : {&g_tally, local}) {
        if (!t) continue;
        ++t->total;
        if (rel == "exact") ++t->exact;
        else if (rel == "fifth") ++t->fifth;
        else if (rel == "relative") ++t->relative;
        else if (rel == "parallel") ++t->parallel;
        else if (rel == "NONE") ++t->none;
    }
    if (rel != "exact" || std::getenv("KEY_TEST_VERBOSE"))
        std::printf("  %-36s truth %-4s est %-4s conf %.2f margin %.2f  %s\n", name.c_str(), key::name(truth).c_str(),
                    e.key >= 0 ? key::name(e.key).c_str() : "-", e.confidence, e.margin, rel.c_str());
    return rel == "exact";
}

key::Estimate est(const std::vector<float>& x, uint32_t sr = kSr) { return key::estimateKey(x.data(), x.size(), sr); }

void testKeys() {
    std::printf("keys (every progression in all 12 tonics; only misses are listed)\n");
    const Timbre timbres[] = {Timbre::Piano, Timbre::Pad, Timbre::Organ, Timbre::Saw};
    std::map<std::string, Tally> per;
    uint32_t seed = 1;
    for (const auto& p : progressions()) {
        Tally t;
        for (int tonic = 0; tonic < 12; ++tonic) {
            SongSpec s;
            s.tonic = tonic;
            s.prog = &p;
            s.timbre = timbres[(tonic + seed) % 4];
            s.seconds = 32;
            s.seed = seed++;
            const int truth = key::make(tonic, p.minor);
            report(std::string(p.name) + " in " + key::name(truth), truth, est(render(s)), &t);
        }
        per[p.name] = t;
        std::printf("  %-14s %2d / 12 exact, %d relative, %d fifth, %d other\n", p.name, t.exact, t.relative, t.fifth,
                    t.total - t.exact - t.relative - t.fifth);
    }
    // Clear-cut progressions: every key exact.
    CHECK(per["I-IV-V-I"].exact == 12);
    CHECK(per["i-iv-V-i"].exact == 12);
    CHECK(per["i-iv-i-V"].exact == 12);
    CHECK(per["I-vi-IV-V"].exact >= 11);
    CHECK(per["ii-V-I"].exact + per["ii-V-I"].fifth >= 11);
    CHECK(per["I-V-vi-IV"].exact >= 10);
    CHECK(per["i-VII-VI-V"].exact >= 10);
    // The relative major's chords: the minor key or its relative, never something else.
    CHECK(per["i-VI-III-VII"].exact + per["i-VI-III-VII"].relative == 12);
    CHECK(per["i-VI-III-VII"].exact >= 6);
}

void testRelative() {
    std::printf("relative major / minor\n");
    const auto& major = progressions()[0];   // I-IV-V-I
    const auto& minor = progressions()[4];   // i-iv-V-i
    int ok = 0;
    for (int tonic = 0; tonic < 12; ++tonic) {
        SongSpec a;
        a.tonic = tonic;
        a.prog = &major;
        a.seed = 100 + tonic;
        SongSpec b = a;
        b.tonic = (tonic + 9) % 12;   // the relative minor
        b.prog = &minor;
        const auto ea = est(render(a)), eb = est(render(b));
        const bool both = ea.key == key::make(tonic, false) && eb.key == key::make((tonic + 9) % 12, true);
        ok += both;
        if (!both)
            std::printf("  %s / %s: %s / %s\n", key::name(key::make(tonic, false)).c_str(), key::name(key::make((tonic + 9) % 12, true)).c_str(),
                        key::name(ea.key).c_str(), key::name(eb.key).c_str());
    }
    std::printf("  %d / 12 pairs told apart\n", ok);
    CHECK(ok == 12);
}

void testRobust() {
    std::printf("robust\n");
    const auto& pop = progressions()[1];
    const auto& minor = progressions()[4];
    struct Case {
        std::string name;
        SongSpec s;
    };
    std::vector<Case> cases;
    auto add = [&](std::string n, const Progression& p, int tonic, auto tweak) {
        SongSpec s;
        s.prog = &p;
        s.tonic = tonic;
        s.seed = static_cast<uint32_t>(cases.size() + 500);
        tweak(s);
        cases.push_back({std::move(n), s});
    };
    add("pop in D with drums", pop, 2, [](SongSpec& s) { s.drums = true; });
    add("minor in F# with drums", minor, 6, [](SongSpec& s) { s.drums = true; });
    add("pop in Bb, noise 20 dB", pop, 10, [](SongSpec& s) { s.snrDb = 20; });
    add("minor in E, noise 10 dB", minor, 4, [](SongSpec& s) { s.snrDb = 10; });
    add("pop in A, drums + noise 15 dB", pop, 9, [](SongSpec& s) {
        s.drums = true;
        s.snrDb = 15;
    });
    add("pop in G at 432 Hz", pop, 7, [](SongSpec& s) { s.tuning = -31.8; });
    add("minor in C, +45 cents", minor, 0, [](SongSpec& s) { s.tuning = 45; });
    add("pop in Eb at 44.1 kHz", pop, 3, [](SongSpec& s) { s.sr = 44100; });
    add("minor in B, 10 s", minor, 11, [](SongSpec& s) { s.seconds = 10; });
    add("pop in F, saw timbre + drums", pop, 5, [](SongSpec& s) {
        s.timbre = Timbre::Saw;
        s.drums = true;
    });
    int exact = 0;
    for (const auto& c : cases) {
        const int truth = key::make(c.s.tonic, c.s.prog->minor);
        const auto e = est(render(c.s), c.s.sr);
        exact += report(c.name, truth, e);
        if (c.name.find("432") != std::string::npos) {
            std::printf("  tuning measured %+.1f cents (truth -31.8)\n", e.tuningCents);
            CHECK(std::abs(e.tuningCents + 31.8) < 8);
        }
        if (c.name.find("+45") != std::string::npos) {
            std::printf("  tuning measured %+.1f cents (truth +45)\n", e.tuningCents);
            CHECK(std::abs(e.tuningCents - 45) < 8);
        }
    }
    std::printf("  %d / %zu exact\n", exact, cases.size());
    CHECK(exact >= static_cast<int>(cases.size()) - 1);
}

void testNoKey() {
    std::printf("no key\n");
    const size_t n = 30 * kSr;
    std::vector<float> noise(n), drums(n, 0.f), silence(n, 0.f), sine(n);
    for (auto& v : noise) v = 0.3f * uniform();
    for (size_t at = 0; at + kSr / 2 < n; at += kSr / 2) {
        addKick(drums, at, 0.6f, kSr);
        addHat(drums, at + kSr / 4, 0.3f, kSr);
    }
    for (size_t i = 0; i < n; ++i) sine[i] = 0.3f * static_cast<float>(std::sin(2 * std::numbers::pi * 440.0 * i / kSr));
    const auto en = est(noise), ed = est(drums), es = est(silence), et = est(sine);
    std::printf("  noise: %s (contrast %.2f conf %.2f)  drums: %s (contrast %.2f conf %.2f)  silence: %s  sine: %s (contrast %.2f conf %.2f)\n",
                en.key >= 0 ? key::name(en.key).c_str() : "-", en.contrast, en.confidence,
                ed.key >= 0 ? key::name(ed.key).c_str() : "-", ed.contrast, ed.confidence,
                es.key >= 0 ? key::name(es.key).c_str() : "-", et.key >= 0 ? key::name(et.key).c_str() : "-", et.contrast, et.confidence);
    CHECK(en.key == key::kNone);
    CHECK(ed.key == key::kNone);
    CHECK(es.key == key::kNone);
    CHECK(et.key == key::kNone || key::tonic(et.key) == 9);   // one note: A (major or minor) at most
    std::vector<float> tiny(2 * kSr, 0.1f);
    CHECK(est(tiny).key == key::kNone);   // under 4 s
}

void testEnergy() {
    std::printf("energy\n");
    const auto& pop = progressions()[1];
    SongSpec pad;
    pad.prog = &pop;
    pad.timbre = Timbre::Pad;
    auto quiet = render(pad);
    for (auto& v : quiet) v *= 0.08f;
    SongSpec ballad = pad;
    ballad.timbre = Timbre::Piano;
    auto mid = render(ballad);
    for (auto& v : mid) v *= 0.3f;
    SongSpec dance = pad;
    dance.timbre = Timbre::Saw;
    dance.drums = true;
    auto loud = render(dance);
    double l1 = 0, c1 = 0, o1 = 0, l2 = 0, c2 = 0, o2 = 0, l3 = 0, c3 = 0, o3 = 0;
    const double e1 = key::estimateEnergy(quiet.data(), quiet.size(), kSr, &l1, &c1, &o1);
    const double e2 = key::estimateEnergy(mid.data(), mid.size(), kSr, &l2, &c2, &o2);
    const double e3 = key::estimateEnergy(loud.data(), loud.size(), kSr, &l3, &c3, &o3);
    std::printf("  quiet pad %.2f (%.1f dB, %.0f Hz, onsets %.3f)\n  ballad    %.2f (%.1f dB, %.0f Hz, onsets %.3f)\n"
                "  dance     %.2f (%.1f dB, %.0f Hz, onsets %.3f)\n",
                e1, l1, c1, o1, e2, l2, c2, o2, e3, l3, c3, o3);
    CHECK(e1 >= 0 && e1 < e2 && e2 < e3);
    CHECK(e1 < 0.35 && e3 > 0.6);
    auto louder = mid;
    for (auto& v : louder) v *= 2.5f;
    CHECK(key::estimateEnergy(louder.data(), louder.size(), kSr) > e2);
    std::vector<float> tiny(kSr, 0.1f);
    CHECK(key::estimateEnergy(tiny.data(), tiny.size(), kSr) < 0);
}

// ---- file -----------------------------------------------------------------------------------------------------------

void writeWav(const fs::path& file, const std::vector<float>& mono, uint32_t sr) {
    std::ofstream f(file, std::ios::binary);
    const uint32_t channels = 2, bytes = static_cast<uint32_t>(mono.size() * channels * 2);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4);
    u32(36 + bytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(static_cast<uint16_t>(channels));
    u32(sr);
    u32(sr * channels * 2);
    u16(static_cast<uint16_t>(channels * 2));
    u16(16);
    f.write("data", 4);
    u32(bytes);
    for (float v : mono) {
        const auto s = static_cast<int16_t>(std::clamp(v, -1.f, 1.f) * 30000);
        u16(static_cast<uint16_t>(s));
        u16(static_cast<uint16_t>(s));
    }
}

fs::path tempDir() {
    wchar_t buf[MAX_PATH];
    GetTempPathW(MAX_PATH, buf);
    fs::path p = fs::path(buf) / (L"shadetube-key-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(p);
    return p;
}

void testFile() {
    std::printf("file\n");
    const fs::path dir = tempDir();
    const fs::path wav = dir / L"song in E minor.wav";
    SongSpec s;
    s.prog = &progressions()[4];
    s.tonic = 4;
    s.seconds = 100;
    s.sr = 44100;
    s.drums = true;
    writeWav(wav, render(s), s.sr);
    key::Analysis a;
    double seen = 0;
    const auto r = tempo::analyzeFile(wav.wstring(), "audio/wav", 70, nullptr, [&](const float* mono, size_t frames, uint32_t rate) {
        seen = static_cast<double>(frames) / rate;
        const auto t0 = std::chrono::steady_clock::now();
        a = key::analyze(mono, frames, rate);
        std::printf("  key + energy of %.1f s at %u Hz: %.0f ms\n", seen, rate,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    });
    std::printf("  ok %d, %.1f s analysed (decode %.0f ms): %s conf %.2f, energy %.2f, %.1f BPM\n", r.ok, r.seconds, r.decodeMs,
                key::name(a.key.key).c_str(), a.key.confidence, a.energy, r.tempo.bpm);
    CHECK(r.ok);
    CHECK(seen >= 69 && seen <= 71);
    CHECK(a.key.key == key::make(4, true));
    CHECK(a.energy > 0);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// ---- order ----------------------------------------------------------------------------------------------------------

uint64_t idHash(int i) {
    uint64_t h = 1469598103934665603ull ^ static_cast<uint64_t>(i) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 32);
}

std::vector<flow::Item> randomSet(int n, uint32_t seed, double unknownShare = 0) {
    std::mt19937 rng(seed);
    std::vector<flow::Item> items(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        auto& it = items[static_cast<size_t>(i)];
        it.tie = idHash(i + static_cast<int>(seed) * 100000);
        if (std::uniform_real_distribution<double>(0, 1)(rng) < unknownShare) continue;
        it.bpm = static_cast<float>(80 + rng() % 90);
        it.key = static_cast<int>(rng() % 24);
        it.energy = static_cast<float>((rng() % 1000) / 1000.0);
    }
    return items;
}

double meanCost(const std::vector<flow::Item>& items, const std::vector<int>& order, size_t count) {
    double s = 0;
    size_t n = 0;
    for (size_t i = 1; i < count && i < order.size(); ++i) {
        s += flow::transitionCost(items[static_cast<size_t>(order[i - 1])], items[static_cast<size_t>(order[i])]);
        ++n;
    }
    return n ? s / static_cast<double>(n) : 0;
}

void testOrder() {
    std::printf("order\n");
    {   // determinism and input-order independence
        auto items = randomSet(120, 7);
        const auto a = flow::order(items);
        const auto b = flow::order(items);
        CHECK(a.order == b.order);
        std::vector<int> perm(items.size());
        for (size_t i = 0; i < perm.size(); ++i) perm[i] = static_cast<int>(i);
        std::shuffle(perm.begin(), perm.end(), std::mt19937(99));
        std::vector<flow::Item> shuffled;
        for (int i : perm) shuffled.push_back(items[static_cast<size_t>(i)]);
        const auto c = flow::order(shuffled);
        std::vector<int> mapped;
        for (int i : c.order) mapped.push_back(perm[static_cast<size_t>(i)]);
        CHECK(mapped == a.order);
        // A permutation of all rows; applying it again changes nothing (idempotent).
        std::vector<int> sorted = a.order;
        std::sort(sorted.begin(), sorted.end());
        bool perm2 = true;
        for (size_t i = 0; i < sorted.size(); ++i) perm2 = perm2 && sorted[i] == static_cast<int>(i);
        CHECK(perm2);
        std::vector<flow::Item> again;
        for (int i : a.order) again.push_back(items[static_cast<size_t>(i)]);
        const auto d = flow::order(again);
        bool same = true;
        for (size_t i = 0; i < d.order.size(); ++i) same = same && d.order[i] == static_cast<int>(i);
        CHECK(same);
        // Smoother than the input order and than random orders.
        const double before = meanCost(items, perm, items.size()), after = meanCost(items, a.order, items.size());
        std::printf("  120 songs: mean transition cost %.3f -> %.3f (input order), %d compatible neighbours of %zu\n", before, after,
                    [&] {
                        int n = 0;
                        for (size_t i = 1; i < a.order.size(); ++i)
                            n += st::audio::key::compatible(items[static_cast<size_t>(a.order[i - 1])].key, items[static_cast<size_t>(a.order[i])].key);
                        return n;
                    }(),
                    a.order.size() - 1);
        CHECK(after < before * 0.6);
    }
    {   // unknown songs: at the end, in their own order
        auto items = randomSet(60, 11, 0.25);
        const auto r = flow::order(items);
        std::vector<int> unknown;
        for (size_t i = 0; i < items.size(); ++i)
            if (items[i].bpm <= 0 && items[i].key < 0) unknown.push_back(static_cast<int>(i));
        CHECK(r.known == static_cast<int>(items.size() - unknown.size()));
        CHECK(std::vector<int>(r.order.begin() + r.known, r.order.end()) == unknown);
        CHECK(!unknown.empty());
    }
    {   // only a BPM or only a key: still ordered
        std::vector<flow::Item> items(4);
        items[0].bpm = 120;
        items[1].key = 3;
        items[2].bpm = 121;
        items[3].key = 3;
        for (int i = 0; i < 4; ++i) items[static_cast<size_t>(i)].tie = idHash(i);
        const auto r = flow::order(items);
        CHECK(r.known == 4);
    }
    {   // half / double time: 70 sits well next to 140, not next to 100
        flow::Item a, b, c;
        a.bpm = 70;
        b.bpm = 140;
        c.bpm = 100;
        CHECK(flow::transitionCost(a, b) < flow::transitionCost(a, c));
        CHECK(flow::bpmCost(128, 130) < flow::bpmCost(128, 140) && flow::bpmCost(87, 174) < 0.25);
    }
    {   // a set built of compatible chains: every neighbour compatible
        std::vector<flow::Item> items;
        for (int i = 0; i < 24; ++i) {
            flow::Item it;
            it.key = key::parse(std::to_string(i % 12 + 1) + (i < 12 ? "A" : "B"));
            it.bpm = 122 + static_cast<float>(i % 5);
            it.energy = 0.5f;
            it.tie = idHash(i * 31);
            items.push_back(it);
        }
        std::shuffle(items.begin(), items.end(), std::mt19937(5));
        const auto r = flow::order(items);
        int compatibleN = 0;
        for (size_t i = 1; i < r.order.size(); ++i)
            compatibleN += key::compatible(items[static_cast<size_t>(r.order[i - 1])].key, items[static_cast<size_t>(r.order[i])].key);
        std::printf("  the wheel shuffled: %d / 23 neighbours compatible\n", compatibleN);
        CHECK(compatibleN >= 21);
    }
    {   // the moves that write an order (a Spotify playlist): replayed one by one they give the order; as few as possible
        auto replay = [](int n, const std::vector<flow::Move>& moves) {
            std::vector<int> list(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) list[static_cast<size_t>(i)] = i;
            for (auto it = moves.rbegin(); it != moves.rend(); ++it) {   // any order: the anchors never move
                for (const int r : it->rows) list.erase(std::find(list.begin(), list.end(), r));
                const auto at = it->after < 0 ? list.begin() : std::find(list.begin(), list.end(), it->after) + 1;
                list.insert(at, it->rows.begin(), it->rows.end());
            }
            return list;
        };
        std::mt19937 rng(11);
        bool allOk = true;
        for (int n : {0, 1, 2, 5, 40, 300}) {
            std::vector<int> o(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) o[static_cast<size_t>(i)] = i;
            allOk &= flow::movesFor(o).empty();   // already in order: nothing moves
            std::shuffle(o.begin(), o.end(), rng);
            allOk &= replay(n, flow::movesFor(o)) == o;
        }
        CHECK(allOk);
        const auto m = flow::movesFor({1, 2, 3, 4, 0});
        CHECK(m.size() == 1 && m[0].rows == std::vector<int>{0} && m[0].after == 4);
        const auto rev = flow::movesFor({4, 3, 2, 1, 0});   // one row stays, the rest go to the top as one block
        CHECK(rev.size() == 1 && rev[0].rows.size() == 4 && rev[0].after == -1);
        std::vector<int> big(500);
        for (int i = 0; i < 500; ++i) big[static_cast<size_t>(i)] = i;
        std::shuffle(big.begin(), big.end(), rng);
        const size_t blocks = flow::movesFor(big).size();
        std::printf("  a shuffled list of 500 rows: %zu moves\n", blocks);
        CHECK(blocks < 80);
    }
    {   // the energy curve: calm start, the peak in the second half, an easier end
        auto items = randomSet(200, 23);
        const auto r = flow::order(items);
        auto meanE = [&](double from, double to) {
            double s = 0;
            int n = 0;
            for (size_t i = static_cast<size_t>(from * r.order.size()); i < static_cast<size_t>(to * r.order.size()); ++i, ++n)
                s += items[static_cast<size_t>(r.order[i])].energy;
            return n ? s / n : 0;
        };
        const double start = meanE(0, 0.15), peak = meanE(0.55, 0.8), end = meanE(0.92, 1.0);
        std::printf("  energy: first 15 %% %.2f, 55-80 %% %.2f, last 8 %% %.2f\n", start, peak, end);
        CHECK(start < peak - 0.25 && end < peak - 0.1);
    }
    {   // the queue: the first song follows the playing one
        auto items = randomSet(30, 3);
        flow::Item playing;
        playing.key = 21;
        playing.bpm = 124;
        playing.energy = 0.5f;
        flow::Options o;
        o.anchor = playing;
        const auto r = flow::order(items, o);
        const auto& first = items[static_cast<size_t>(r.order[0])];
        double best = 1e9;
        for (const auto& it : items) best = std::min<double>(best, flow::transitionCost(playing, it));
        std::printf("  after a playing 8A / 124: first %s / %.0f (cost %.2f, best %.2f)\n", key::camelot(first.key).c_str(), first.bpm,
                    flow::transitionCost(playing, first), best);
        CHECK(flow::transitionCost(playing, first) <= best + 0.35);
    }
    {   // edge cases
        CHECK(flow::order({}).order.empty());
        std::vector<flow::Item> one(1);
        one[0].bpm = 100;
        CHECK(flow::order(one).order == std::vector<int>{0});
        std::vector<flow::Item> dup(5);
        for (auto& d : dup) {
            d.bpm = 120;
            d.key = 4;
            d.energy = 0.4f;
        }
        const auto r = flow::order(dup);   // identical songs (the same id): their own order
        CHECK((r.order == std::vector<int>{0, 1, 2, 3, 4}));
    }
    {   // timing
        for (int n : {500, 5000}) {
            auto items = randomSet(n, 77, 0.1);
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = flow::order(items);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::printf("  %d songs: %.0f ms, mean cost %.3f\n", n, ms, meanCost(items, r.order, static_cast<size_t>(r.known)));
            CHECK(ms < (n > 1000 ? 8000 : 1500));
        }
    }
}

// ---- timing ---------------------------------------------------------------------------------------------------------

void testTiming() {
    std::printf("timing\n");
    SongSpec s;
    s.prog = &progressions()[1];
    s.seconds = 70;
    s.drums = true;
    const auto x = render(s);
    const auto t0 = std::chrono::steady_clock::now();
    const auto e = est(x);
    const auto t1 = std::chrono::steady_clock::now();
    const double en = key::estimateEnergy(x.data(), x.size(), kSr);
    const auto t2 = std::chrono::steady_clock::now();
    const double keyMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double enMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
    std::printf("  70 s: key %.1f ms (%s), energy %.1f ms (%.2f)\n", keyMs, key::name(e.key).c_str(), enMs, en);
    CHECK(keyMs + enMs < 3000);   // a Debug build
}

int runFiles(int argc, char** argv) {
    for (int i = 2; i < argc; ++i) {
        const fs::path p = std::u8string(reinterpret_cast<const char8_t*>(argv[i]));
        std::string mime;
        const auto ext = p.extension().string();
        if (ext == ".m4a" || ext == ".mp4") mime = "audio/mp4";
        else if (ext == ".mp3") mime = "audio/mpeg";
        else if (ext == ".webm") mime = "audio/webm";
        else if (ext == ".flac") mime = "audio/flac";
        else if (ext == ".wav") mime = "audio/wav";
        key::Analysis a;
        double ms = 0;
        const auto r = tempo::analyzeFile(p.wstring(), mime, 70, nullptr, [&](const float* mono, size_t frames, uint32_t rate) {
            const auto t0 = std::chrono::steady_clock::now();
            a = key::analyze(mono, frames, rate);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        });
        std::printf("%-56s %s %-4s %-3s %-6s conf %.2f margin %.2f energy %.2f  %5.1f BPM  (decode %.0f ms, key+energy %.0f ms) %s\n",
                    p.filename().string().c_str(), r.ok ? "ok " : "ERR", a.key.key >= 0 ? key::name(a.key.key).c_str() : "-",
                    key::camelot(a.key.key).c_str(), key::musical(a.key.key).c_str(), a.key.confidence, a.key.margin, a.energy,
                    r.tempo.bpm, r.decodeMs, ms, r.error.c_str());
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2 && std::string(argv[1]) == "file") return runFiles(argc, argv);
    std::set<std::string> only;
    for (int i = 1; i < argc; ++i) only.insert(argv[i]);
    auto run = [&](const char* name, void (*fn)()) {
        if (only.empty() || only.contains(name)) fn();
    };
    run("notation", testNotation);
    run("keys", testKeys);
    run("relative", testRelative);
    run("robust", testRobust);
    run("nokey", testNoKey);
    run("energy", testEnergy);
    run("file", testFile);
    run("order", testOrder);
    run("timing", testTiming);
    if (g_tally.total)
        std::printf("\naccuracy over %d signals: %d exact (%.0f %%), %d fifth, %d relative, %d parallel, %d none; MIREX score %.3f\n",
                    g_tally.total, g_tally.exact, 100.0 * g_tally.exact / g_tally.total, g_tally.fifth, g_tally.relative,
                    g_tally.parallel, g_tally.none, g_tally.score());
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall key checks passed\n");
    return 0;
}
