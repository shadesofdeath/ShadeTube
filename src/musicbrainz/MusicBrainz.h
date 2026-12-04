#pragma once
// Open music catalog client: MusicBrainz (metadata), Cover Art Archive (covers), ListenBrainz (popularity,
// similar artists, fresh releases) and Wikidata/Wikimedia Commons (artist photos). All public APIs, no keys.
//
// Etiquette (enforced here):
//  - MusicBrainz: max 1 request/second per client (global rate limiter shared by all threads), a meaningful
//    User-Agent "ShadeTube/<ver> ( <contact> )", 503 -> back off and retry.
//  - Responses are cached on disk (cache/mb/<hash>.json) with TTLs (lookups 7 days, searches 1 day,
//    ListenBrainz stats 12 hours) so the app feels instant and stays far below the limits.
//
// Blocking and thread-safe: call from worker threads (st::async).
#include "catalog/Credits.h"
#include "catalog/Models.h"
#include "musicbrainz/Parse.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::mb {

using CT = YoutubeExplode::CancellationToken;
using namespace st::catalog;

struct ApiError : std::runtime_error {
    int status = 0;
    ApiError(int s, const std::string& what) : std::runtime_error(what), status(s) {}
};

// --- MusicBrainz ------------------------------------------------------------------------------------------
// Search (Lucene query built from free text). Albums = release groups (official Album/EP/Single).
SearchResults search(const std::string& query, int limit = 12, const CT& ct = {});
std::vector<Artist> searchArtists(const std::string& query, int limit = 20, const CT& ct = {});
std::vector<Album> searchAlbums(const std::string& query, int limit = 20, const CT& ct = {});
std::vector<Track> searchTracks(const std::string& query, int limit = 30, const CT& ct = {});

Artist artist(const std::string& artistId, const CT& ct = {});           // + tags, + Commons image
// All release groups of an artist (paged internally), newest first, split by type in ArtistPage.
std::vector<Album> artistReleaseGroups(const std::string& artistId, const CT& ct = {});
// Release group + tracklist of its most representative official release (prefers the earliest official
// release in the user's region "XW"/"TR"/any, CD/Digital over vinyl, fewest bonus tracks).
Album album(const std::string& releaseGroupId, const CT& ct = {});
// The release group of one release (a pasted musicbrainz.org/release/ link). "" when MusicBrainz names none.
std::string releaseGroupOfRelease(const std::string& releaseId, const CT& ct = {});
// One recording as a Track: title, artist credit, length and its best (official, album first) release group as the
// album. Throws ApiError (404 for an unknown MBID).
Track recording(const std::string& recordingId, const CT& ct = {});
// Who made a recording: its artist credit, its artist relationships (performers, producers, engineers), the writers of
// its works and its label relationships as sources (one lookup, cached like the others). Throws ApiError.
Credits recordingCredits(const std::string& recordingId, const CT& ct = {});
// The recordings MusicBrainz has for a song known only by name (a Spotify track, a local file), best first, at most
// `max`: a search for the title and the artist, then detail::rankRecordings (same title and artist, length within
// 10 s, most releases). Empty when none matches.
std::vector<std::string> findRecordings(const std::string& title, const std::string& artist, int durationMs, size_t max = 3,
                                        const CT& ct = {});
// Credits of a song by name: the first of findRecordings' recordings with relationships beyond its artist credit
// (else the first one's credit alone). Empty Credits (provider "musicbrainz") when MusicBrainz doesn't know the song.
Credits songCredits(const std::string& title, const std::string& artist, int durationMs, const CT& ct = {});
// The recordings that carry these ISRCs (playlist imports, app/CatalogMatch): one search per 20 ISRCs ("isrc:A OR
// isrc:B ..."), rate limited like every request. ISRC (upper case) -> its recordings, most releases first; ISRCs
// MusicBrainz doesn't know are absent.
std::unordered_map<std::string, std::vector<Track>> recordingsByIsrc(const std::vector<std::string>& isrcs,
                                                                      const CT& ct = {});
// The release group of a release with this barcode (UPC / EAN; with and without leading zeros), "" = none.
std::string releaseGroupByBarcode(const std::string& barcode, const CT& ct = {});

// The songs a recording is related to ("Şarkı hakkında", app/SongInfo): what it samples / is sampled in and its
// remixes from its own relationships (one lookup), then the covers of its work, or the original it covers (one more
// lookup of the first work). Lookups are cached like the others. Throws ApiError.
struct SongRelations {
    std::vector<detail::RelatedRecording> samples, sampledIn, remixOf, remixedBy, coverOf, coveredBy;
    bool empty() const {
        return samples.empty() && sampledIn.empty() && remixOf.empty() && remixedBy.empty() && coverOf.empty() && coveredBy.empty();
    }
};
SongRelations recordingRelations(const std::string& recordingId, const CT& ct = {});
// A song known only by name: the first of findRecordings' (at most two) recordings that relates to anything, else
// empty relations.
SongRelations songRelations(const std::string& title, const std::string& artist, int durationMs, const CT& ct = {});
// The artist's Spotify URI from its MusicBrainz URL relationships ("spotify:artist:<id>", "" = none linked): the
// artist page's lookup (shared cache). Concerts of open-catalog artists (app/ArtistEvents). Throws ApiError.
std::string spotifyArtistOf(const std::string& artistId, const CT& ct = {});
// Announced release groups of these artists (MBIDs): one search per 15 artists ("(arid:A OR arid:B ...) AND
// firstreleasedate:[<tomorrow> TO 2100-12-31]", cached like searches), each with its first release date; the caller
// keeps the ones that are really ahead (MusicBrainz' range also matches a bare "2026"). Throws ApiError.
std::vector<Album> upcomingReleaseGroups(const std::vector<std::string>& artistIds, const std::string& tomorrow,
                                         const CT& ct = {});

// --- ListenBrainz ----------------------------------------------------------------------------------------
std::vector<Track> topTracksForArtist(const std::string& artistId, int limit = 10, const CT& ct = {});
std::vector<Artist> similarArtists(const std::string& artistId, int limit = 12, const CT& ct = {});
std::vector<Artist> trendingArtists(const std::string& range = "week", int limit = 20, const CT& ct = {});
std::vector<Album> trendingAlbums(const std::string& range = "week", int limit = 20, const CT& ct = {});
std::vector<Track> trendingTracks(const std::string& range = "week", int limit = 30, const CT& ct = {});
std::vector<Album> freshReleases(int days = 14, int limit = 30, const CT& ct = {});

// Optional ListenBrainz user token (https://listenbrainz.org/settings/). Since 2026 LB requires a token for
// /1/popularity/top-recordings-for-artist; without one topTracksForArtist() ranks the artist's MusicBrainz
// recordings by LB's public bulk popularity endpoint instead. Also read from env ST_LISTENBRAINZ_TOKEN.
void setListenBrainzToken(std::string token);

// --- Composite ------------------------------------------------------------------------------------------
ArtistPage artistPage(const std::string& artistId, const CT& ct = {});

// An artist's genres (MusicBrainz' curated genres, most votes first, at most 5): of `mbid`, else of the artist found
// by `name` (detail::pickArtistByName over an exact-name artist search). Two requests for a name, one for an MBID.
// `mbid` of the result: the artist the genres are of ("" = not found).
struct ArtistGenres {
    std::string mbid;
    std::vector<std::string> genres;
};
ArtistGenres artistGenres(const std::string& mbid, const std::string& name, const CT& ct = {});

// An artist's country for the statistics' world map (app/ArtistCountries): of `mbid` (the artist page's lookup, shared
// cache), else of the artist found by `name` (an exact-name artist search, detail::pickArtistHit). MusicBrainz'
// "country", else the artist's area walked up to its country (detail::resolveAreaCountry: area lookups with
// inc=area-rels; an area's answer is kept 180 days and serves every artist from there). One request for most artists,
// two or three for an artist known only by its city. `country`: ISO 3166-1 alpha-2, "" = unknown; `mbid`: the artist
// it is of ("" = not found). Throws ApiError / transport errors (also of an area lookup: nothing is kept then).
struct ArtistCountry {
    std::string mbid;
    std::string country;
};
ArtistCountry artistCountry(const std::string& mbid, const std::string& name, const CT& ct = {});

// Well-known artists of a country (ISO 3166-1 alpha-2) for the world map's "Bu ülkeden keşfet" where YouTube Music
// has no chart: one artist search "country:XX" (100 hits), ranked by tag votes (detail::rankCountryArtists). id = the
// MBID. Kept like every search.
std::vector<ArtistRef> countryArtists(const std::string& country, size_t limit, const CT& ct = {});

} // namespace st::mb
