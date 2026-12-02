#pragma once
// Musical keys as numbers, names and Camelot codes: what the key detection (audio/Key) finds, what files' tags say
// (ID3 TKEY, Vorbis INITIALKEY / KEY, MP4 initialkey) and what the app shows ("Ton": "8A" or "A min"). Standalone
// (std only): the rule lists, the flow order and the tests compile it directly.
//
// A key is 0..23: 0..11 major with its tonic's pitch class (C = 0, C# = 1, ... B = 11), 12..23 minor (12 = C minor,
// 21 = A minor). -1 = none / unknown.
//
// Camelot wheel: the 24 keys on a clock of 12 numbers; B = major, A = minor. A number holds a major key and its
// relative minor (8B C major, 8A A minor); one step around the wheel is a fifth (9B G major, 7B F major). Mixing
// rules of thumb, as DJ software uses them: the same code, one step either way with the same letter, and the other
// letter with the same number (relative major / minor) are compatible.
#include <string>
#include <string_view>

namespace st::audio::key {

inline constexpr int kNone = -1;
inline constexpr int kCount = 24;

inline bool valid(int k) { return k >= 0 && k < kCount; }
inline bool isMinor(int k) { return k >= 12; }
inline int tonic(int k) { return k % 12; }
inline int make(int tonicPc, bool minor) { return ((tonicPc % 12 + 12) % 12) + (minor ? 12 : 0); }
// The relative major / minor (same notes): C major <-> A minor.
int relative(int k);

// "C", "C#m", "Eb", "Bbm": the ID3 TKEY form (at most three characters; flats / sharps as DJ software spells them:
// Db Eb F# Ab Bb major, C#m Ebm F#m G#m Bbm minor).
std::string name(int k);
// "8A" / "8B".
std::string camelot(int k);
int camelotNumber(int k);              // 1..12 (0 for none)
// "C maj" / "A min" (the musical form the app shows).
std::string musical(int k);
// The Open Key code: "1d" (C major) .. "12m".
std::string openKey(int k);

// Reads a key as tags and people write it: "Am", "A min", "A minor", "Amin", "a", "C#m", "Dbm", "E♭", "F♯ major",
// "8A", "08B", "1m" / "1d" (Open Key), "C:min". kNone for "o" (off key), "" and anything else.
int parse(std::string_view text);

// Steps between two keys' numbers around the wheel (0..6).
int camelotSteps(int a, int b);
// Same key, the relative major / minor, or one step around the wheel with the same letter.
bool compatible(int a, int b);
// How well two keys follow each other in a mix, 0 (the same key) .. 1 (a clash): same 0, relative / ±1 0.15,
// diagonal (±1 and the other letter) and ±2 0.45, the parallel major / minor 0.5, then by distance.
float harmonicCost(int a, int b);

} // namespace st::audio::key
