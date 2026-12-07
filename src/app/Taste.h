#pragma once
// Öğrenen öneriler in the app (docs/DEVELOPMENT.md "Taste model"; the model itself is app/TasteModel).
//
// Learning: every song that stops being current is classified (app/TasteModel classify(): heard to the end, skipped,
// left in the middle) from the furthest position the player reached and the time ListenStats measured; a like or a block
// while it plays counts more. The song's features were taken when it started (the session so far, the part of the day),
// so the model learns what it would have predicted then. A new queue started by the user teaches nothing about the
// song it replaced. Songs the app chose (smart shuffle's recommendations, endless playback, a radio, a station) teach
// fully; songs the user chose a little. Nothing is learned in a private session, from radio stations or podcasts.
//
// Building: the embeddings and the profile are made on a worker from the listening history (ListenStats, imported
// plays included) and the liked songs: when the history loads, after kRebuildPlays new plays, every kRebuildHours, and
// when the account changes. Until the first build (or below taste::kMinListens plays) the prior weights work alone.
//
// Storage: taste-model.json of the active account (accounts::file): the ranker's weights and counters, written at most
// every minute and at exit (core/SafeFile). The embeddings are not stored: they are rebuilt from the history.
//
// Ranking: rerank() orders a source's songs by the model (UI thread, cheap) and remembers them as the app's picks with
// the reason, which the track menus show ("Neden önerildi").
#include "app/TasteModel.h"
#include "catalog/Models.h"

#include <string>
#include <vector>

namespace st::app::taste {

inline constexpr size_t kRebuildPlays = 40;
inline constexpr int64_t kRebuildHours = 12;

// Settings::tasteModel: learning and reranking on.
bool enabled();
// The model has been built from the history (it knows the user's songs).
bool ready();

struct RerankOptions {
    size_t keep = 0;               // 0 = every song, in the new order
    double discovery = 0.5;        // the "Tanıdık ↔ Keşif" knob
    float diversity = 0.3f;        // MMR's lambda
    bool sourceOrder = true;       // the input's order means something (a radio's): it is a feature
    bool markPicked = true;        // the songs count as the app's picks (learning, "Neden önerildi")
};
// `tracks` in the model's order (the best `keep`). Unchanged (but still marked) when the feature is off.
std::vector<catalog::Track> rerank(std::vector<catalog::Track> tracks, Source source, const RerankOptions& opt = {});

// Why the app picked `trackId` ("Ruh haline uyuyor"...), "" when it didn't or there is nothing to say.
std::wstring reasonText(const std::string& trackId);

// Forgets what the ranker learned (the weights back to the prior); the history stays.
void reset();

} // namespace st::app::taste
