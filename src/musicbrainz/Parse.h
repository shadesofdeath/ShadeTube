#pragma once
// Internal: pure JSON -> catalog model mapping and query building (no I/O). Exposed for offline tests.
// Every accessor tolerates missing keys / wrong types / nulls.
#include "catalog/Credits.h"
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace st::mb::detail {

using json = nlohmann::json;
using namespace st::catalog;

// ---- safe accessors ------------------------------------------------------------------------------------------
const json& get(const json& j, std::string_view key);            // null json if missing / not an object
std::string str(const json& j, std::string_view key);            // "" unless string
int64_t num(const json& j, std::string_view key, int64_t def = 0);
const json& arr(const json& j, std::string_view key);            // empty array unless array

// ---- Lucene queries ------------------------------------------------------------------------------------------
bool hasFieldPrefix(std::string_view query);                     // "tag:rock", "artist:\"x\"" ... -> pass through
std::string luceneEscape(std::string_view text);
std::string artistQuery(const std::string& q);
std::string releaseGroupQuery(const std::string& q);
std::string recordingQuery(const std::string& q);

// ---- MusicBrainz ---------------------------------------------------------------------------------------------
std::vector<ArtistRef> parseArtistCredit(const json& credit);
std::vector<std::string> parseTags(const json& entity, size_t max = 8);   // sorted by vote count desc
// MusicBrainz' curated genres of an entity looked up with inc=genres ("genres": [{"name", "count"}]), most votes first;
// genres nobody voted for (count < 1) and those with under a quarter of the top genre's votes (a stray vote) are left out.
std::vector<std::string> parseGenres(const json& entity, size_t max = 8);
// The artist search hit that is `name` itself: score >= 90, the same name folded (case / accents), and of several
// such the one with the most tag votes (a well-known artist over a namesake); "" when none has any votes.
std::string pickArtistByName(const json& searchRoot, const std::string& name);
Artist parseArtist(const json& a);                                        // search hit or lookup
std::vector<Artist> parseArtistSearch(const json& root, int limit);
std::string wikidataId(const json& artistLookup);                        // "Q485771" from url-rels, or ""
std::string commonsFileFromRels(const json& artistLookup);              // "image" rel to Commons, or ""
std::string wikidataImageFile(const json& entityData);                   // claim P18, or ""
std::vector<Image> commonsImages(const std::string& fileName);           // Special:FilePath 250/500/1000
// The artist's own places from the lookup's url-rels (current ones only, one per kind, at most 8): the official
// homepage ("website") and profiles on Instagram, X / Twitter ("twitter"), Facebook, YouTube, TikTok, SoundCloud,
// Bandcamp. Streaming services, databases and the like are left out.
std::vector<ArtistLink> parseArtistLinks(const json& artistLookup);
// sitelinks.<wiki>.title of a Wikidata entity ("trwiki" -> "Duman (müzik grubu)"), or "".
std::string wikipediaTitle(const json& entityData, const std::string& wiki);
// Wikipedia's REST page summary (rest_v1/page/summary): the lead as plain text and the article's address. Empty for a
// disambiguation page or an answer without an extract.
struct WikiSummary {
    std::string text, url;
};
WikiSummary parseWikipediaSummary(const json& summary);

Album parseReleaseGroup(const json& rg);                                 // search hit / browse / lookup
std::vector<Album> parseReleaseGroupSearch(const json& root, bool freeText, int limit);
std::vector<Album> parseReleaseGroupBrowse(const json& root);
bool isOtherRelease(const Album& a);          // secondary Compilation/Live/Remix/DJ-mix/Demo
void sortNewestFirst(std::vector<Album>& albums);

struct RecordingHit {
    Track track;
    int releaseCount = 0;
    bool official = false;
    double score = 0;          // MusicBrainz search score
    std::vector<std::string> isrcs;   // the recording's ISRCs (search answers carry them)
};
std::vector<RecordingHit> parseRecordingHits(const json& root);
std::vector<Track> rankRecordingSearch(std::vector<RecordingHit> hits, const std::string& query, bool freeText,
                                       int limit);
// Top tracks without ListenBrainz' auth-only endpoint: artist recordings + bulk popularity (recording_mbid ->
// total_listen_count). Groups versions of the same title, ranks by listens then by release count.
std::vector<Track> rankTopTracks(std::vector<RecordingHit> hits, const std::unordered_map<std::string, int64_t>& listens,
                                 int limit);
std::unordered_map<std::string, int64_t> parsePopularity(const json& root);

// ---- Credits -------------------------------------------------------------------------------------------------
// A recording lookup with inc=artist-credits+artist-rels+work-rels+work-level-rels+label-rels -> Credits (provider
// "musicbrainz"): the artist credit as main artists, the recording's artist relationships (instrument / vocal /
// performer, producer, engineer / mix / mastering / recording...), its works' writers (composer, lyricist, writer,
// arranger...) and its label relationships as sources.
Credits parseRecordingCredits(const json& recording);
// A song's title as MusicBrainz names the recording: "(feat. X)" / "[with X]" parts and a " - 2011 Remaster" /
// " - Radio Edit" style suffix dropped.
std::string searchableTitle(std::string_view title);
// The recordings of a search answer that can be the song, best first: the same title (case / punctuation ignored,
// searchableTitle), the artist among its credit, and a length within 10 s when both are known (no length counts as
// 5 s off). Within 2 s / 5 s / 10 s of the song, the recording on the most releases comes first (MusicBrainz has
// duplicates of a song with few releases and no relationships), then the closest, then the higher score.
std::vector<std::string> rankRecordings(const json& searchRoot, std::string_view title, std::string_view artist, int durationMs);
std::string pickRecording(const json& searchRoot, std::string_view title, std::string_view artist, int durationMs);   // the first, or ""

// ---- Song relations ("Şarkı hakkında", app/SongInfo) --------------------------------------------------------
// A related recording: MBID, title, its artist credit as one line, the first credited artist and the length.
struct RelatedRecording {
    std::string id, title, artist, mainArtist;
    int durationMs = 0;
};
// A recording lookup with inc=recording-rels+work-rels+artist-credits -> what it samples ("samples material"
// forward) and is sampled in (backward), what it is a remix of ("remix" forward) and its remixes (backward), the works
// it performs and whether that performance is a cover. Mash-ups, edits, DJ-mixes and music videos are left out; each
// related recording once (title + artist).
struct RecordingRelations {
    std::vector<RelatedRecording> samples, sampledIn, remixOf, remixedBy;
    std::vector<std::string> workIds;
    bool cover = false;
    std::string artist;   // the looked-up recording's first credited artist
};
RecordingRelations parseRecordingRelations(const json& recording);
// A work lookup with inc=recording-rels+artist-credits -> its covers (performances marked "cover", not medleys or
// partial ones; one per artist, not by `exceptArtist`) and its originals (performances that are neither covers nor live,
// one per artist), each at most `max`.
struct WorkRecordings {
    std::vector<RelatedRecording> covers, originals;
};
WorkRecordings parseWorkRecordings(const json& work, const std::string& exceptArtist, size_t max = 12);
// The Spotify artist MusicBrainz links an artist to (url-rels to open.spotify.com/artist/<id>): "spotify:artist:<id>"
// or "".
std::string spotifyArtistId(const json& artistLookup);

// ---- Countries (the statistics' world map, app/ArtistCountries) ---------------------------------------------------
// The ISO 3166-1 alpha-2 country an area stands for by its own codes: "iso-3166-1-codes" (a country: "GB"), else the
// country part of "iso-3166-2-codes" (a subdivision: "GB-ENG" -> "GB"). Upper case; "" when it has neither (a city;
// search hits carry no codes at all).
std::string areaCountryCode(const json& area);
// The area an area lookup (inc=area-rels) is part of: its "part of" relationship in the backward direction (a country
// or subdivision above it), or a null json.
const json& parentArea(const json& areaLookup);
// An artist's country from an artist lookup or search hit: "country", else its area's own codes; "" when the area must
// be looked up (or there is none).
std::string artistCountryCode(const json& artist);
// The artist search hit that is `name` for the world map: an exact (folded) name with score >= 90; of several, the
// one with the most tag votes (pickArtistByName's rule), but a lone exact-name hit counts without votes too. A null
// json when none (or several without votes: a guess between namesakes).
const json& pickArtistHit(const json& searchRoot, const std::string& name);
// Walks an area up to its country: its own codes, else the area lookup of each "part of" step (`lookupArea` answers an
// area id with its inc=area-rels lookup; nullopt = it failed), at most `maxSteps` lookups. A city is usually one lookup
// (its subdivision carries an ISO 3166-2 code). "" when nothing leads to a country.
std::string resolveAreaCountry(const json& area, const std::function<std::optional<json>(const std::string& areaId)>& lookupArea,
                               int maxSteps = 4);
// The hits of a country's artist search ("country:XX") that are from `country`, ranked for the world map's "Bu ülkeden
// keşfet" where YouTube Music has no chart: those with tag votes, the most votes first (the artists listeners know get
// tagged most; MusicBrainz has no play counts), ties in search order; at most `limit`. id = the MBID.
std::vector<ArtistRef> rankCountryArtists(const json& searchRoot, const std::string& country, size_t limit);

// Representative release of a release group lookup (inc=releases+media). "" if none.
std::string pickRepresentativeRelease(const json& rgLookup);
void applyRelease(Album& album, const json& release);   // tracks, label, totalTracks, releaseId

// ---- ListenBrainz --------------------------------------------------------------------------------------------
std::vector<Image> caaReleaseImages(const std::string& releaseMbid, int64_t caaId);
std::vector<Artist> parseLbArtists(const json& root, int limit);          // stats/sitewide/artists
std::vector<Album> parseLbReleaseGroups(const json& root, int limit);     // stats/sitewide/release-groups
std::vector<Track> parseLbRecordings(const json& root, int limit);        // sitewide recordings / top-recordings
std::vector<Album> parseFreshReleases(const json& root, int limit);
std::vector<Artist> parseSimilarArtists(const json& root, const std::string& selfId, int limit);

} // namespace st::mb::detail
