#pragma once
// "Şarkı hakkında" (docs/DEVELOPMENT.md, "About the song"): what a song is about and how it is related to others -
// the songs it samples or is sampled in, interpolates or is interpolated by, the covers and remixes. The source is
// Genius (the web site's own JSON endpoints, as the lyrics search in LyricSearch.h: genius.com/api/search/song finds
// the song, genius.com/api/songs/<id>?text_format=plain gives its description and song_relationships; no key). The
// app falls back to MusicBrainz' relationships (app/SongInfo) and resolves every related song in the active catalog.
//
// Blocking: call from a worker thread. Standalone (core only): tests compile it directly (recorded answers).
#include "lyrics/LyricSearch.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace st::lyrics {

// How a related song is related to this one (Genius' relationship_type names; MusicBrainz' are mapped to them).
enum class Relation {
    Samples,          // this song samples it
    SampledIn,        // it samples this song
    Interpolates,     // this song interpolates it
    InterpolatedBy,
    CoverOf,          // this song is a cover of it
    CoveredBy,
    RemixOf,          // this song is a remix of it
    RemixedBy,
    LiveVersionOf,
    PerformedLiveAs,
};
inline constexpr int kRelationCount = 10;
// "samples" -> Samples ...; false for kinds that aren't shown (translations, "unknown").
bool relationFromName(const std::string& name, Relation& out);
const char* relationName(Relation r);   // the Genius name ("sampled_in"), used in the cache file

struct RelatedSong {
    std::string title;        // UTF-8, as the source names it
    std::string artist;       // its primary artist(s) as shown
    std::string mainArtist;   // the first primary artist (what a catalog search looks for)
    std::string imageUrl;     // a small cover (Genius' 300 px thumbnail), "" = none
    int year = 0;             // 0 = unknown
    std::string url;          // the source's page ("" = none)
};

struct RelationGroup {
    Relation relation = Relation::Samples;
    std::vector<RelatedSong> songs;   // the source's order, at most kMaxPerRelation
};
inline constexpr size_t kMaxPerRelation = 12;

struct SongFacts {
    std::string source;        // kSourceGenius or "musicbrainz"
    std::string title, artist; // the song as the source names it
    std::string url;           // its page there ("" = none)
    std::string description;   // plain text, paragraphs separated by '\n' ("" = none)
    std::vector<RelationGroup> relations;   // in Relation order, only non-empty groups
    bool empty() const { return description.empty() && relations.empty(); }
};

// Genius' /api/search/song answer -> the id of the hit that is the song `title` by one of `artists` (lyrics::sameSong;
// translations and Genius' own pages skipped), 0 = none.
int64_t pickGeniusSong(const std::string& searchBody, const std::string& title, const std::vector<std::string>& artists);
// Genius' /api/songs/<id>?text_format=plain answer -> the facts: the description (plain; Genius' "?" placeholder and
// bare links dropped, blank lines collapsed) and the relationships (translations out, each song once, at most
// kMaxPerRelation per kind). nullopt = not a song answer.
std::optional<SongFacts> parseGeniusSong(const std::string& body);

// The whole lookup: search for "<title> <main artist>", pick the song, fetch it. nullopt = Genius could not be asked
// (offline, HTTP error, a bot check); empty facts (source set) = Genius doesn't know the song. `transport` unset = the
// shared client (SearchTransport from LyricSearch.h).
std::optional<SongFacts> geniusSongFacts(const std::string& title, const std::vector<std::string>& artists,
                                         const YoutubeExplode::CancellationToken& ct = {}, const SearchTransport& transport = {});

} // namespace st::lyrics
