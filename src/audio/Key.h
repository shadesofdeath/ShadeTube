#pragma once
// The musical key and the energy of music, estimated in-tree from the audio (no dependency, no network): the app's own
// analysis (app/Bpm) runs it on the same decoded excerpt as the tempo (audio/Tempo: 70 s of mono at 11.025 kHz from
// 20 % into the song). Standalone (st_audio; tests/key). Notation, Camelot codes and compatibility: audio/KeyNotation.
//
// Key, an HPCP-style chroma and key profiles:
//   1. Spectral peaks: 8192-point Hann frames every 4096 samples (0.74 s windows, 1.35 Hz bins at 11.025 kHz), local
//      maxima between 50 Hz and 3.5 kHz within 60 dB of the frame's loudest, at most 60 per frame, frequency and
//      magnitude refined by a parabola through the log magnitudes.
//   2. Tuning: the peaks' deviation from equal temperament (A = 440 Hz) as a magnitude-weighted circular mean (a song
//      tuned to 432 Hz or a quarter tone off lands on its own grid).
//   3. Chroma: every peak (magnitude compressed by a square root) adds to the pitch classes of the fundamentals it may be
//      the 1st..4th harmonic of (weights 1, 0.6, 0.36, 0.22), spread over neighbouring classes with a cos² window one
//      semitone wide; each frame is normalized to its maximum (silent frames left out) and the frames are summed.
//      A separate bass chroma (peaks under 250 Hz, fundamentals only) is kept too.
//   4. The 24 keys: the Pearson correlation of the chroma with two published key profiles, rotated to every tonic -
//      Temperley's ("What's key for key", 1999) and Faraldo's EDMA (2016, derived from electronic dance music),
//      averaged - plus a small bonus when the bass chroma is strongest on the key's tonic (the tonic in the bass tells
//      a key from its relative major / minor, which share their notes). The best key wins; `confidence` is its
//      correlation (0..1) and `margin` how far ahead of the runner-up it is.
//   5. No key: a chroma too flat to tell (noise, drums only, speech: the summed chroma's coefficient of variation under
//      kMinContrast) or a best correlation under kMinCorrelation.
// Energy (0..1, the "energy curve" of the flow order, app/SmartOrder): loudness (RMS in dBFS), brightness (the spectral
// centroid) and onset density (spectral flux on 46 ms frames) mixed 0.45 / 0.25 / 0.30. Comparable between songs, not
// a measurement in any unit.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace st::audio::key {

inline constexpr double kMinCorrelation = 0.45;
inline constexpr double kMinContrast = 0.12;

struct Estimate {
    int key = -1;              // 0..23 (audio/KeyNotation), -1 = no key found
    double confidence = 0;     // correlation of the best key (0..1)
    double margin = 0;         // (best - second best) / best
    double tuningCents = 0;    // the excerpt's tuning against A = 440 Hz
    double contrast = 0;       // the chroma's coefficient of variation (tonal content)
    std::vector<double> chroma;   // the summed chroma, C..B, normalized to its maximum (tests, debugging)
    std::vector<double> scores;   // the 24 keys' scores
};

struct Analysis {
    Estimate key;
    double energy = -1;        // 0..1, -1 = not measured (too short)
    double loudnessDb = 0;     // RMS of the excerpt, dBFS
    double centroidHz = 0;
    double onsetDensity = 0;
};

// Mono samples at any rate of at least 8 kHz (the app passes Tempo's 11.025 kHz excerpt). At least 4 s.
Estimate estimateKey(const float* mono, size_t frames, uint32_t rate);
double estimateEnergy(const float* mono, size_t frames, uint32_t rate, double* loudnessDb = nullptr,
                      double* centroidHz = nullptr, double* onsetDensity = nullptr);
Analysis analyze(const float* mono, size_t frames, uint32_t rate);

} // namespace st::audio::key
