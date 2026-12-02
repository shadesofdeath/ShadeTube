#pragma once
// Genres, the app side (the pure part: app/Genres.h): which genres a song or an artist has on this PC, and learning
// artists' genres from MusicBrainz in the background. Used by the Library's genre chips, the "tür:" filter of every
// song list and the rule lists' "Tür" field.
//
// Where a genre comes from, best first:
// - a local file's own genre tag (Yerel dosyalar: ID3 TCON / MP4 ©gen / Vorbis GENRE, local::Entry::genres);
// - the artist's genres from the local files' tags (the genres of their files, the 3 most common);
// - MusicBrainz' genres of the artist (its curated genre list, most votes first), kept in artist-genres.json (per PC).
// A song from a catalog has its first artist's genres (the first credit with any known).
//
// MusicBrainz lookups (Settings::genreLookup, on by default; nothing is sent while it is off): the Library's artists,
// its albums' artists, the most liked artists and the playing song's artist are queued (want()); one artist every
// 20 s, two requests for a name (an exact-name artist search, then the genre lookup), one for a MusicBrainz artist.
// Answers are kept 180 days, "none found" 30 days, and they serve every credit with that name.
//
// Reads go through an immutable snapshot (rebuilt about a second after a change), so a worker (the rule lists'
// evaluation) may hold it. UI thread otherwise.
#include "catalog/Models.h"
#include "core/Async.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::ui {
class Column;
}

namespace st::app::genrelookup {

struct Snapshot {
    std::unordered_map<std::string, std::vector<std::string>> localTracks;   // local track id -> its genre tags
    std::unordered_map<std::string, std::vector<std::string>> localArtists;  // "n:<key>" -> genres of their files
    std::unordered_map<std::string, std::vector<std::string>> musicBrainz;   // artist id / "n:<key>" -> genres
    uint64_t revision = 0;

    std::vector<std::string> ofArtist(const catalog::ArtistRef& a) const;   // "" credits: none
    std::vector<std::string> ofTrack(const catalog::Track& t) const;
};

std::shared_ptr<const Snapshot> snapshot();
std::vector<std::string> ofTrack(const catalog::Track& t);
std::vector<std::string> ofArtist(const catalog::ArtistRef& a);
uint64_t revision();                                             // bumps with every new snapshot
void subscribe(Lifetime::Ref owner, std::function<void()> fn);   // a new snapshot (dies with `owner`)

// Queue MusicBrainz lookups for these artists (those not known yet or stale; nothing while lookups are off).
void want(const std::vector<catalog::ArtistRef>& artists);
size_t knownArtists();                                           // artists with an answer (any, MusicBrainz)

void init();                                                     // from initContentFilters()
void buildSettingsRows(ui::Column* c, const std::function<void()>& rebuild);   // Ayarlar › İçerik filtreleri

} // namespace st::app::genrelookup
