#pragma once
// Genres of songs, albums and artists from real data, for the Library's genre chips, the "tür:" filter of every song
// list and the rule lists' "Tür" field. The pure part: spellings and keys, ID3v1 codes, splitting tag values, counting
// genres over a set of items, and the per-PC store of artist genres (artist-genres.json). The app side
// (app/GenreLookup.cpp) knows where genres come from:
// - a local file's genre tag (Yerel dosyalar: ID3 TCON, MP4 ©gen, Vorbis GENRE; local::Entry::genres);
// - MusicBrainz' tags of an artist (its community genres): learnt whenever the app reads a MusicBrainz artist (the
//   artist page, the statistics' lookups) and, for the Library's and the rule lists' artists, looked up by name in
//   MusicBrainz' artist search (an exact name match), a few a minute in the background, kept 30 days.
// Spotify has no genres in what the app reads (Pathfinder's artist overview has none; spclient metadata/4/artist dropped
// its "genre" field, checked 2026-12-02), YouTube Music gives none per song or artist. Moods: no source has them per
// song (YouTube Music's "Moods & moments" are editorial playlists), so there are none.
//
// Standalone (core only): tests compile it directly. ArtistGenres is not thread-safe (one owner thread).
#include "catalog/Models.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace st::app::genres {

// "Hip-Hop", "hip hop", "HIP_HOP" -> "hip hop": case, accents and the Turkish I folded, '-', '_' and runs of spaces
// made one space. "" for an empty / numeric-only value.
std::string key(std::string_view genre);
// How a genre is shown: a spelling with capitals is kept; an all-lower-case one gets capital word starts ("turkish rock"
// -> "Turkish Rock", "r&b" -> "R&B").
std::string label(std::string_view genre);
// The genres in one tag value: split at ';' ',' '/' '|' '\' and NUL; ID3v1 codes ("(17)", "17", "(17)Rock") become
// their names; "(RX)" / "(CR)" (remix / cover) and empty parts are dropped; duplicates (by key) once.
std::vector<std::string> split(std::string_view tagValue);
// The same over several values (a multi-valued tag).
std::vector<std::string> splitAll(const std::vector<std::string>& values);
const char* id3v1(int code);   // the ID3v1 / Winamp genre name of a code, nullptr outside 0..191

bool has(const std::vector<std::string>& genres, std::string_view wantedKey);   // one of them has this key

struct Count {
    std::string key;
    std::string label;      // the most used spelling (ties: the first seen)
    int items = 0;          // items with the genre (an item counts once per genre)
};
// The genres of a set of items, most common first (ties: by label), only those of at least `minItems` items, at most
// `max` of them. `perItem[i]` are item i's genres in any spelling.
std::vector<Count> aggregate(const std::vector<std::vector<std::string>>& perItem, int minItems = 1, size_t max = 30);

// ---- Artist genres (artist-genres.json, per PC) --------------------------------------------------------------------

struct ArtistEntry {
    std::vector<std::string> genres;   // most used first; empty = looked up, none found
    int64_t at = 0;                    // unix seconds of the answer
    std::string source;                // "musicbrainz"
};

class ArtistGenres {
public:
    // An artist's store key: its id, else "n:" + its folded name.
    static std::string keyOf(const catalog::ArtistRef& a);
    static std::string nameKey(std::string_view name);   // "n:" + folded name

    void set(const catalog::ArtistRef& a, std::vector<std::string> genres, int64_t at, std::string source);
    // By id, then by name (an answer for "n:<name>" serves every credit of that name).
    const ArtistEntry* find(const catalog::ArtistRef& a) const;
    // Known and younger than maxAge (an empty answer counts as known).
    bool fresh(const catalog::ArtistRef& a, int64_t now, int64_t maxAge) const;
    size_t size() const { return map_.size(); }
    uint64_t revision() const { return revision_; }
    const std::unordered_map<std::string, ArtistEntry>& entries() const { return map_; }

    bool load(const std::filesystem::path& file);    // false: no / unreadable file (the store starts empty)
    bool save(const std::filesystem::path& file) const;   // atomic; at most kMaxEntries, the newest kept
    static constexpr size_t kMaxEntries = 20'000;

private:
    std::unordered_map<std::string, ArtistEntry> map_;
    uint64_t revision_ = 1;
};

} // namespace st::app::genres
