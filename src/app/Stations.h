#pragma once
// Radio builder ("Radyo oluştur", docs/DEVELOPMENT.md "Radio builder"): saved stations of several seeds, played as an
// endless queue. app/StationMix is the model and the mix; this is the store, the engine and the UI entry points
// (the builder dialog and the Radyo page's section are app/StationsUi.cpp).
//
// Store: stations.json of the active account (accounts::file), written on every change; at most kMaxStations.
// Playing: a station is a queue with the context "station:<id>". Starting one (or its queue running low, whatever
// Ayarlar' endless playback says) fetches its songs on a worker:
//   1. the seed artists' MusicBrainz ids (an MBID seed needs none; found ids are saved into the station),
//   2. discovery: ListenBrainz LB Radio. With a connected ListenBrainz account its explore endpoint takes the troi prompt
//      of the seeds; otherwise (or when that fails) the public blocks LB Radio is made of: each seed artist's radio
//      (its and similar artists' recordings) and the tags' radio (genres and moods), interleaved, then named by LB's
//      recording metadata (title, artists, year, cover, ISRCs) — in the mode the knob asks for,
// then on the UI thread the familiar pool (liked songs, history, local files by the artists involved), the mix
// (StationMix: share, era, blocklist, queue, artist rules) and, on a worker again, the discovery songs found in the
// active catalog (Spotify / YouTube Music through app/CatalogMatch; MusicBrainz keeps the recordings). The fetched
// discovery pool is kept for the session (per definition) and fetched fresh when it runs low.
// Works signed in and out (LB Radio needs no account; the active catalog decides what the songs become).
#include "app/StationMix.h"
#include "core/Async.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace st::app::stations {

// ---- store (UI thread) ------------------------------------------------------------------------------------------------
const std::vector<Station>& all();            // newest played / created first
const Station* find(const std::string& id);
// Adds (an empty id gets one) or replaces a station; returns its id. "" when kMaxStations exist already.
std::string save(Station s);
void remove(const std::string& id);
void subscribe(Lifetime::Ref owner, std::function<void()> fn);   // the list changed

// ---- playing ----------------------------------------------------------------------------------------------------------
bool isStationContext(const std::string& uri);   // "station:<id>"
// Fetches and plays a station (replaces the queue; a toast says what happens). Dropped when another queue starts first.
void start(const std::string& id);
// The queue of a playing station runs low (Radio.cpp's endlessCheck hands it over): the next batch is appended.
void queueLow(bool fromPlayer);

// ---- UI (app/StationsUi.cpp) ------------------------------------------------------------------------------------------
// The builder dialog: a new station (optionally with a first seed) or one to edit ("" = new).
void openBuilder(const std::string& editId = {}, std::optional<Seed> firstSeed = {});
void confirmRemove(const std::string& id);   // "“<ad>” silinsin mi?"
// A song as a pick (the track menu's "Bununla radyo oluştur…"): titled songs with an artist, not stations / episodes.
bool canSeed(const catalog::Track& t);
Seed seedOf(const catalog::Track& t);
// "Radyo oluştur": the builder's entry for the page title / palette.
struct PaletteCommand {
    std::string key;
    std::wstring title, subtitle;
    std::string icon;
    std::function<void()> run;
};
std::vector<PaletteCommand> paletteCommands();   // "Radyo oluştur" + "İstasyonu çal: <ad>" for each station

} // namespace st::app::stations

namespace st::ui {
class Column;
}

namespace st::app::stations {
// The Radyo page's "Senin istasyonların" section: the stations' tiles (play, edit, delete) or an invitation to build
// one. Rebuilt into `section` (cleared first).
void buildSection(ui::Column* section);
}
