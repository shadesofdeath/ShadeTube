#pragma once
// "Akıllı sırala": an order of songs that flows, from their key, tempo and energy (app/Bpm: tags or the app's own
// analysis). Pure and standalone (std + audio/KeyNotation; the rule lists and tests/key compile it directly).
//
// Cost of a transition a -> b (0..1): 0.55 x the keys' harmonic cost (audio/KeyNotation::harmonicCost: the same key 0,
// the relative major / minor and one step around the Camelot wheel 0.15, ... a clash 1; a key of low confidence leans
// towards the neutral 0.35 an unknown key gets) + 0.45 x the tempos' cost (|log2 ratio|, half / double time counted as
// the same tempo with a small penalty; 12 % apart is a full 1; unknown 0.35).
// The energy curve: a song's energy (the analysis', mixed with its tempo; tempo alone when there is no analysis) should
// follow a target that starts calm, builds to its peak at 70 % of the list and eases out to the middle at the end. The
// target spans the list's own energies (10th to 90th percentile), so a set of loud songs is ordered among itself; a
// set whose energies hardly differ is ordered by its transitions alone.
//
// The order: greedy - each place takes the song with the lowest transition cost from the previous one + 0.9 x its
// distance from the curve's target there (exact search, pruned by the energy distance) - then passes of swaps within
// 12 places while they lower the total. Ties go to the song with the smaller `tie` (a hash of its id), so the result
// depends only on the set of songs, not the order they came in: sorting an already sorted list changes nothing.
// Songs with neither a key nor a tempo ("unknown") go to the end, in the order they came.
#include <cstdint>
#include <optional>
#include <vector>

namespace st::app::flow {

struct Item {
    float bpm = 0;               // 0 = unknown
    int key = -1;                // 0..23 (audio/KeyNotation), -1 = unknown
    float keyConfidence = 1;     // 0..1
    float energy = -1;           // 0..1, -1 = unknown
    uint64_t tie = 0;            // a stable identity (hash of the track id) for ties
    bool known() const { return bpm > 0 || key >= 0; }
};

struct Options {
    bool curve = true;           // follow the energy curve (else transitions only)
    std::optional<Item> anchor;  // the song before the first one (the queue: the one playing)
};

struct Result {
    std::vector<int> order;      // indices into the items: a permutation of all of them
    int known = 0;               // order[0, known) are ordered; the rest are the unknown songs in their input order
    double cost = 0;             // mean transition cost of the ordered part
};

Result order(const std::vector<Item>& items, const Options& options = {});

float bpmCost(float a, float b);
float transitionCost(const Item& a, const Item& b);
// The curve's target (0 = the list's calmest, 1 = its most energetic) at p = 0..1 through the list.
double curve(double p);
// The energy the order uses for a song (0..1; -1 = unknown): the analysis' mixed with the tempo, or the tempo's.
float energyOf(const Item& it);

} // namespace st::app::flow
