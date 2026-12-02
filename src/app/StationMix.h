#pragma once
// Radio builder ("Radyo oluştur", docs/DEVELOPMENT.md "Radio builder"): a saved station's definition, its JSON
// (stations.json, per account) and the mix of one batch of songs. Standalone (core + catalog + app/SmartMix), so tests
// compile it directly; the fetching, the player and the UI are app/Stations.
//
// A station has up to kMaxSeeds seeds (artists, songs, genres / tags, moods), a "Tanıdık ↔ Keşif" knob (0 = the
// user's own songs, 1 = only new ones) and an optional era (a range of years). Each batch interleaves two pools:
//   familiar   the user's own songs (liked, history, local files) by the seeds' artists or the artists the station
//              brings up — about familiarShare(discovery) of the batch, never more than the pool has;
//   discovery  ListenBrainz LB Radio's recordings for the seeds (similar artists, tags). A discovery song the user
//              already has is the same song as a familiar one: the familiar copy is kept.
// Every batch: blocked songs, songs already in the queue (same id, or the same folded title + artist) and songs out of
// the era are left out; one artist at most kMaxPerArtist times and never twice in a row when it can be helped.
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::stations {

inline constexpr int kMaxSeeds = 5;
inline constexpr int kMaxStations = 50;
inline constexpr int kMaxPerArtist = 3;    // per batch
inline constexpr int kFirstBatch = 30;     // songs when a station starts
inline constexpr int kNextBatch = 25;      // songs added when its queue runs low
inline constexpr int kMinYear = 1900, kMaxYear = 2100;

enum class SeedKind { Artist, Track, Tag, Mood };
const char* seedKindName(SeedKind k);   // "artist" / "track" / "tag" / "mood"

struct Seed {
    SeedKind kind = SeedKind::Artist;
    std::string id;        // catalog id: an artist / song ("spotify:artist:…", "ytm:…", an MBID); "" for tags / moods
    std::string name;      // the artist's name, the song's title, the tag ("trip hop"), the mood's tag ("chill")
    std::string artist;    // a song's artist
    std::string mbid;      // the artist's MusicBrainz id once known (an MBID catalog id needs no lookup)
    std::string image;     // the artist's picture / the song's cover (the station's tile), "" = none
    bool operator==(const Seed&) const = default;
};

struct Station {
    std::string id;              // "st<time><n>"
    std::wstring name;           // "" = defaultName()
    std::vector<Seed> seeds;
    float discovery = 0.5f;      // 0 = familiar .. 1 = discovery
    int eraFrom = 0, eraTo = 0;  // years, inclusive; 0 = open
    int64_t createdAt = 0;       // unix seconds
    int64_t playedAt = 0;        // last start (0 = never): the Radyo page lists the recent ones first
    bool hasEra() const { return eraFrom > 0 || eraTo > 0; }
};

// Moods: MusicBrainz / ListenBrainz tags with a name in the UI language ("chill" -> "Sakin").
struct Mood {
    const char* tag;
    const wchar_t* label;   // translated (tr(): the table is made on first use, after i18n::init)
};
const std::vector<Mood>& moods();
// Genres offered as one-click seeds (ListenBrainz tags).
const std::vector<std::string>& genres();
// What a seed is called in the UI: a mood by its translated name, a tag by setTagLabeler's name (the Radyo page's
// translated genres; else the tag capitalized), anything else by its name.
std::wstring seedLabel(const Seed& s);
void setTagLabeler(std::wstring (*labeler)(std::string_view tag));
// "1990–2009", "1990+", "–2009"; "" without an era.
std::wstring eraText(const Station& s);
// A MusicBrainz id ("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", lower-case hex).
bool isMbid(const std::string& s);

// "Daft Punk, Justice, house" from the seeds (the first three, then "+n").
std::wstring defaultName(const Station& s);
std::wstring displayName(const Station& s);   // the user's name, else defaultName()
// "%60 keşif · 1990–2009" (the Radyo page's tile, the palette).
std::wstring summary(const Station& s);
// The station's key for caches: changes when anything that shapes its songs changes (seeds, knob, era).
std::string definitionKey(const Station& s);

// Familiar part of a batch for the knob: 0.75 * (1 - discovery), so even full "Tanıdık" keeps a quarter new songs.
double familiarShare(double discovery);

nlohmann::json toJson(const std::vector<Station>& list);
// Tolerant: entries without an id or seeds are skipped, seeds clamped to kMaxSeeds, the knob to 0..1, years to
// kMinYear..kMaxYear (from > to swapped), at most kMaxStations.
std::vector<Station> fromJson(const nlohmann::json& j);

// One candidate of a batch: a song and its first release year (0 = unknown).
struct Candidate {
    catalog::Track track;
    int year = 0;
};

struct MixInput {
    std::vector<Candidate> familiar;     // the user's songs that fit (best first)
    std::vector<Candidate> discovery;    // LB Radio's songs (best first)
    double knob = 0.5;                   // the station's "Tanıdık ↔ Keşif" (Station::discovery)
    int eraFrom = 0, eraTo = 0;
    std::function<bool(const catalog::Track&)> blocked;
    std::function<bool(const catalog::Track&)> excluded;   // already in the queue / played in this station
    uint64_t seed = 0;
    int count = kFirstBatch;
};

struct MixResult {
    std::vector<catalog::Track> tracks;
    std::vector<bool> fromDiscovery;     // per track: from the discovery pool (to be found in the active catalog)
    int familiarCount = 0, discoveryCount = 0;
};

// The batch: the era filter (a known year outside it goes; while an era is set, a discovery song without a year goes,
// and a familiar song without one is kept only if its artist has a song inside the era), blocked / excluded /
// duplicate songs out (a song in both pools stays familiar), the familiar share spread evenly through the batch (the
// other pool fills in when one runs dry), the artist rules, and a seeded light shuffle (each song moves at most a few
// places from its rank) so a station sounds different every time.
MixResult mix(const MixInput& in);

} // namespace st::app::stations
