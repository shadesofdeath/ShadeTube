#pragma once
// Client for Spotify's internal Pathfinder GraphQL API (api-partner.spotify.com/pathfinder/v2/query).
// Uses a Bearer access token minted by Auth (from the sp_dc cookie). Returns source-independent
// st::catalog models so the rest of the app doesn't care that the data came from Spotify.
// Blocking + thread-safe: call from worker threads (st::async). Throws st::spotify::ApiError on failure.
#include "catalog/Credits.h"
#include "catalog/Models.h"
#include "spotify/PlaylistTree.h"

#include <YoutubeExplode/Common/Cancellation.hpp>
#include <YoutubeExplode/Http/HttpClient.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace st::spotify {

using CT = YoutubeExplode::CancellationToken;
using namespace st::catalog;

struct ApiError : std::runtime_error {
    int status = 0;
    int retryAfterSec = 0;   // HTTP 429: the server's Retry-After (seconds; 0 = it sent none)
    explicit ApiError(int s, const std::string& what, int retryAfter = 0)
        : std::runtime_error(what), status(s), retryAfterSec(retryAfter) {}
};

// Retry-After header value -> seconds (the delta-seconds form; an HTTP date or garbage gives 0). Capped at a day.
int parseRetryAfter(std::string_view value);

// What one person the user follows is listening to (Spotify's buddy list, the desktop client's "Friend Activity").
struct FriendActivity {
    std::string userUri;       // spotify:user:<name>
    std::string userName;      // display name
    std::string imageUrl;      // avatar ("" when they have none)
    Track track;               // id = spotify:track: (or spotify:episode:) URI, one artist, album {uri, name, cover}
    std::string contextUri;    // what it plays from: spotify:playlist: / album: / artist: ... ("" = unknown); the
                               // legacy spotify:user:<u>:playlist:<id> form is normalized to spotify:playlist:<id>
    std::string contextName;
    int64_t timestampMs = 0;   // when the track started (unix ms)
};

struct UserProfile {
    std::string id;   // spotify:user:<name>
    std::string name; // display name
    std::string username;
    std::string imageUrl;
    bool valid() const { return !id.empty(); }
};

// Where rows go in a playlist (the web player's newPosition): the top / bottom, or in front of / right after the row
// with uid `uid` (Track::uid).
struct PlaylistPosition {
    enum class Kind { Top, Bottom, BeforeUid, AfterUid };
    Kind kind = Kind::Bottom;
    std::string uid;
};

// "Edit details" of a playlist the user owns. Fields left unset stay as they are.
struct PlaylistDetailsChange {
    std::optional<std::string> name;          // never empty (Spotify refuses an empty name)
    std::optional<std::string> description;   // "" clears it
    enum class Cover { Keep, Set, Remove };
    Cover cover = Cover::Keep;
    std::vector<uint8_t> jpeg;                // Cover::Set: the new picture (square JPEG, at most 256 KB)
    bool empty() const { return !name && !description && cover == Cover::Keep; }
};

// What libraryV3 says about a library item beyond the item itself (each field may be missing: 0 / false).
struct LibraryEntry {
    int64_t addedAt = 0;    // unix seconds the user saved / followed / created it
    int64_t playedAt = 0;   // unix seconds it was last played on Spotify
    bool pinned = false;    // pinned to the top of the library
};
// By item URI; folders as "folder:<group id>" (the rootlist id, see PlaylistTree).
using LibraryEntries = std::unordered_map<std::string, LibraryEntry>;

// The kinds of search results that page on their own (the search page's tabs: one persisted query per kind).
enum class SearchKind { Tracks, Albums, Artists, Playlists, Shows, Profiles };

// One page of one kind: only that kind's vector of `results` is filled.
struct SearchBatch {
    SearchResults results;
    int total = 0;          // Spotify's count for the query (an estimate for large ones)
    int nextOffset = -1;    // where the next page starts; -1 = no more
    bool hasMore() const { return nextOffset >= 0; }
};

// A user's public playlists (the profile page), a page at a time.
struct ProfilePlaylists {
    std::vector<Playlist> playlists;
    int total = 0;
    int nextOffset = -1;    // -1 = no more
};

class Api {
public:
    // Called by Session whenever the token is (re)minted. Thread-safe.
    void setCredentials(std::string accessToken, std::string spDc);
    void setAccessToken(std::string accessToken);   // a renewed token for the same cookie
    bool hasCredentials() const;
    // HTTP 401 (Spotify no longer takes the token): asks `renew` for a newer one (blocking, any worker; "" = none to be
    // had) and sends the request once more with it. The Session's TokenRefresher answers: one renewal for all the
    // requests that got the 401 together. Unset = the 401 is the answer.
    void setTokenRenewer(std::function<std::string(const std::string& staleToken)> renew);
    // Tests: every request through this transport instead of the app's shared one.
    void setTransport(std::shared_ptr<YoutubeExplode::Http::IHttpClient> transport);

    UserProfile me(const CT& ct = {});   // also remembers the username (needed by the playlist writes)
    std::string username() const;
    void setUsername(std::string username);

    // The user's library (newest first). Playlists include the "Liked Songs" pseudo-playlist first. Each playlist
    // carries its owner and whether the user may edit it (currentUserCapabilities.canEditItems); track counts
    // come from the rootlist (libraryV3 has none) — `countKnown` is false when that lookup failed. Folders are
    // flattened away (their playlists are listed in libraryV3's order); `outTree`, when non-null, receives the folder
    // tree from the same rootlist read (empty when it failed or the user has no folders). Albums and artists are
    // paged like the playlists (50 a page, at most 20 pages). `outEntries`, when non-null, receives each item's added /
    // played times and pin (playlists: their folders too).
    std::vector<Playlist> libraryPlaylists(const CT& ct = {}, PlaylistTree* outTree = nullptr,
                                           LibraryEntries* outEntries = nullptr);
    std::vector<Album> libraryAlbums(const CT& ct = {}, LibraryEntries* outEntries = nullptr);
    std::vector<Artist> libraryArtists(const CT& ct = {}, LibraryEntries* outEntries = nullptr);

    // Tracks of a playlist (uri = spotify:playlist:...). Liked Songs uri = spotify:collection:tracks.
    // On the first page (offset == 0) `outMeta`/`outOwner`, when non-null, receive the playlist's
    // header (name, description, cover, total, owner, editable) and owner display name. Playlist tracks
    // carry their row `uid` (removeFromPlaylist needs it).
    Page<Track> playlistTracks(const std::string& uri, int offset = 0, int limit = 100, const CT& ct = {},
                               Playlist* outMeta = nullptr, std::string* outOwner = nullptr);

    Album album(const std::string& uri, const CT& ct = {});           // + tracklist
    ArtistPage artistPage(const std::string& uri, const CT& ct = {}); // overview: top tracks, albums, related
    // The overview of every kind (searchDesktop): tracks, albums, artists, playlists, podcasts (shows) and profiles.
    // Episodes, audiobooks and genres are left out.
    SearchResults search(const std::string& query, int limit = 12, const CT& ct = {});
    // `searchV2` of any search query -> results (the kinds it holds). Split out for tests.
    static SearchResults parseSearch(const nlohmann::json& searchV2);
    // One kind, from `offset` (the web player's searchTracks / searchAlbums / searchArtists / searchPlaylists /
    // searchPodcasts / searchUsers, which page with offset + limit). Throws ApiError.
    SearchBatch searchMore(SearchKind kind, const std::string& query, int offset, int limit = 30, const CT& ct = {});
    static SearchBatch parseSearchBatch(SearchKind kind, const nlohmann::json& data);

    // ---- Podcasts and profiles ------------------------------------------------------------------------------------
    // The shows (podcasts) the user follows, most recently added first (libraryV3, the "Podcasts & Shows" filter).
    // Audiobooks are left out. Throws ApiError.
    std::vector<PodcastShow> libraryShows(const CT& ct = {});
    // libraryV3's `data` -> the shows in it (any filter; other item types are skipped). Split out for tests.
    static std::vector<PodcastShow> parseLibraryShows(const nlohmann::json& data, int* totalCount = nullptr);
    // A show's details (queryShowMetadataV2): name, publisher, description, cover. Throws ApiError (404 when it is not
    // a podcast).
    PodcastShow show(const std::string& uri, const CT& ct = {});
    static PodcastShow parseShow(const nlohmann::json& podcastUnionV2);
    // A user's profile and public playlists (spclient user-profile-view/v3, JSON). `userUri` = spotify:user:<name>
    // (or the bare username). Throws ApiError (404: no such user).
    Profile profile(const std::string& userUri, const CT& ct = {});
    ProfilePlaylists profilePlaylists(const std::string& userUri, int offset, int limit = 50, const CT& ct = {});
    static Profile parseProfile(const nlohmann::json& j);
    // The answer to a request of `limit` from `offset`. Spotify drops rows it won't show after paging (a page of 20 may
    // hold 16), so the next page starts at offset + limit, while that is below the (estimated) total.
    static ProfilePlaylists parseProfilePlaylists(const nlohmann::json& j, int offset, int limit);

    // The user's personalized Spotify home feed (the web player's "home" query): shelves such as "Made For
    // <you>", "Jump back in", "Recently played", Daily Mixes, Discover Weekly, "Your top mixes"... Items are
    // playlist / album / artist cards whose `id` is the spotify: URI (Liked Songs maps to kLikedSongsUri).
    // Podcasts, episodes, shows, audiobooks and shelves left empty are skipped. Titles are localized (tr).
    // Throws ApiError (412 when the persisted-query hash was purged and could not be healed, 429 when rate-limited).
    std::vector<Shelf> home(const CT& ct = {});
    // The raw `data` object of the home query and its parser, split so tests can dump / replay fixtures.
    nlohmann::json homeData(int sectionItemsLimit = 10, const CT& ct = {});
    static std::vector<Shelf> parseHome(const nlohmann::json& data);

    // ---- Mutations (write to the user's Spotify account) --------------------------------------------------
    // The web-player token does NOT authorize api.spotify.com/v1 (it 429s everything), so writes go where the
    // web player sends them: Pathfinder mutations (library, playlist items) and the spclient playlist service
    // (create / rename / details / rootlist), plus image-upload.spotify.com for covers. Return true on success
    // (failures are logged, never thrown).
    // ids/uris may be either base62 ids or spotify: URIs.
    bool setTracksSaved(const std::vector<std::string>& ids, bool saved, const CT& ct = {});   // Liked Songs
    bool setAlbumsSaved(const std::vector<std::string>& ids, bool saved, const CT& ct = {});    // saved albums
    bool setArtistsFollowed(const std::vector<std::string>& ids, bool follow, const CT& ct = {});
    // Appends tracks (track ids/URIs) to the end of a playlist (Pathfinder addToPlaylist).
    bool addToPlaylist(const std::string& playlistUri, const std::vector<std::string>& trackUris, const CT& ct = {});
    // Inserts tracks at `at` (addToPlaylist with a position: an undo puts removed rows back where they were).
    bool insertIntoPlaylist(const std::string& playlistUri, const std::vector<std::string>& trackUris,
                            const PlaylistPosition& at, const CT& ct = {});
    // Moves playlist rows (uids, in the order they should end up in) together to `to` (Pathfinder
    // moveItemsInPlaylist: the web player's drag and drop). The rows keep their uids.
    bool moveInPlaylist(const std::string& playlistUri, const std::vector<std::string>& uids, const PlaylistPosition& to,
                        const CT& ct = {});
    // Removes playlist ROWS by their uid (Track::uid from playlistTracks) — not by track uri: a playlist may hold
    // the same track twice, and the web player's removeFromPlaylist takes {playlistUri, uids}.
    bool removeFromPlaylist(const std::string& playlistUri, const std::vector<std::string>& uids, const CT& ct = {});
    // Creates a playlist owned by the user and adds it to the top of their library (rootlist). Returns the new
    // spotify:playlist: URI, or "" on failure.
    std::string createPlaylist(const std::string& name, const std::string& description = {}, const CT& ct = {});
    bool renamePlaylist(const std::string& playlistUri, const std::string& name, const CT& ct = {});
    // Name / description / cover in one playlist change, like the web player's "Edit details": a new cover is uploaded
    // first (image-upload.spotify.com/v4/playlist -> uploadToken), registered with the playlist (register-image ->
    // picture id), then set together with the texts; Cover::Remove clears it (the mosaic of the songs comes back).
    bool updatePlaylistDetails(const std::string& playlistUri, const PlaylistDetailsChange& change, const CT& ct = {});
    // Removes the playlist from the user's library (rootlist). For the user's own playlist this is Spotify's
    // "Delete"; for someone else's it unfollows it.
    bool deletePlaylist(const std::string& playlistUri, const CT& ct = {});
    // The playlist URIs in the user's rootlist (folders flattened), in order. Throws ApiError. Used for counts.
    std::vector<std::string> rootlistPlaylists(const CT& ct = {});
    // Which of `ids` are already saved as Liked Songs (parallel to `ids`).
    std::vector<bool> tracksSaved(const std::vector<std::string>& ids, const CT& ct = {});

    // Spotify's radio for a seed (spotify:track: / artist: / album: / playlist: URI): the URI of the playlist the
    // web player opens for "Go to song radio" (spclient inspiredby-mix/v2/seed_to_playlist), whose tracks come from
    // playlistTracks(). "" when Spotify has no radio for the seed. Throws ApiError.
    std::string radioPlaylist(const std::string& seedUri, const CT& ct = {});

    // ---- Smart shuffle (spotify/Enhance.cpp) --------------------------------------------------------------------
    // What the web player's Smart Shuffle plays: a playlist resolved through the "enhance" lens (spclient
    // context-resolve/v1/<uri>?spotify-apply-lenses=enhance) holds its own songs and Spotify's recommendations
    // (provider "enhanced_recommendation"), and metadata["shuffle.distribution"] "d(N)" is each item's slot in
    // Spotify's shuffled order. Liked Songs have to go through the web player's mirror playlist (kLikedSongsMirror):
    // the collection URI answers 404 with the lens. Works with the web-player token of a free account.
    struct EnhancedItem {
        std::string uri;            // spotify:track:...
        std::string uid;            // the row uid ("minus" names the pick by it)
        bool recommended = false;   // metadata.provider "enhanced_recommendation"
        int slot = 0;               // shuffle.distribution "d(N)" -> N; 0 = missing or unreadable
    };
    // The playlist (a spotify:playlist: URI) through the lens. Throws ApiError.
    std::vector<EnhancedItem> enhancedContext(const std::string& playlistUri, const CT& ct = {});
    // The answer -> its items, in the answer's order. Items without a uri are skipped.
    static std::vector<EnhancedItem> parseEnhancedContext(const nlohmann::json& j);
    // Spotify's picks only, in its order: the recommended items by slot, those without one after them (in the answer's
    // order), each uri once.
    static std::vector<EnhancedItem> enhancedPicks(const std::vector<EnhancedItem>& items);
    // POST playlist/v2/playlist/<id>/signals?spotify-apply-lenses=enhance with one signal, as the web player sends it:
    // "reset" (a new set of picks, sent when Smart Shuffle is turned on; no uid) or "minus" (the pick with row `uid` is
    // dropped and Spotify plans the list again). Throws ApiError.
    void sendEnhanceSignal(const std::string& playlistUri, const std::string& identifier, const std::string& uid = {},
                           const CT& ct = {});
    // The signal's `data`: SignalData{1: lensIdentifier "enhance", 3: itemId = the uid's hex digits as bytes}, base64.
    // An empty (or not hex) uid leaves the item id out ("reset").
    static std::string enhanceSignalData(const std::string& uid);
    static constexpr const char* kLikedSongsMirror = "spotify:playlist:37i9dQZF1F5p3rmiWPIYgZ";

    // One track (spotify:track: URI or base62 id) from the web player's metadata service (spclient metadata/4, JSON):
    // name, artists, album (URI, name, cover) and duration, e.g. for a pasted track link. Throws ApiError (404 when
    // Spotify doesn't know the id).
    Track track(const std::string& uri, const CT& ct = {});
    // The metadata service's track JSON -> Track (split out for tests). Empty id when the JSON has no usable gid.
    static Track parseTrackMetadata(const nlohmann::json& j);
    // Spotify's lyrics for a track (the web player's color-lyrics service: Musixmatch and other providers), as the raw
    // JSON body for lyrics::parseSpotify(). "" when Spotify has none (404). Throws ApiError otherwise (401 / 403 / 429).
    // `language` ("en", optional) goes out as Accept-Language, like the web player's: the translations Spotify sends
    // along ("alternatives") follow it.
    std::string trackLyrics(const std::string& trackId, const CT& ct = {}, const std::string& language = {});
    // A track's credits (the web player's "Credits" dialog: Pathfinder queryTrackCreditsGroupedModal, up to 100
    // contributors; when that query fails for another reason than auth / rate limiting, the older spclient
    // track-credits-view is asked). Contributors with a spotify:artist: URI carry it as their artist id. Empty
    // Credits when Spotify lists none. Throws ApiError.
    Credits trackCredits(const std::string& trackUri, const CT& ct = {});
    // The query's `data` -> Credits (provider "spotify"): trackUnion.creditsTrait.contributors.items[{name, role,
    // roleGroup:{name}, uri | reference.uri}] and creditsTrait.sources.items[{name}]. Split out for tests.
    static Credits parseTrackCredits(const nlohmann::json& data);
    // The legacy track-credits-view JSON {roleCredits:[{roleTitle, artists:[{uri, name, subroles:[...]}]}],
    // sourceNames:[...]} -> Credits.
    static Credits parseLegacyCredits(const nlohmann::json& j);

    // ---- Social (spotify/Social.cpp) ------------------------------------------------------------------------
    // Friend activity: the people the user follows and what they play now / played last (spclient presence-view
    // buddylist), newest first. Throws ApiError (a 429 carries Retry-After).
    std::vector<FriendActivity> friendActivity(const CT& ct = {});
    // The buddylist JSON {"friends":[{timestamp, user:{uri,name,imageUrl}, track:{uri,name,imageUrl,album,artist,
    // context}}]} -> entries, newest first. Entries without a user or a track are dropped.
    static std::vector<FriendActivity> parseBuddylist(const nlohmann::json& j);

    // New releases of the artists the user follows: Spotify's "What's New" feed (queryWhatsNewFeed, music only), as
    // the feed orders them. Albums carry primaryType "Album" / "Single" / "EP" / "Compilation" (the release type, or a
    // guess from the track count when the feed has none) and firstReleaseDate "YYYY-MM-DD". Throws ApiError.
    std::vector<Album> whatsNewReleases(int limit = 50, const CT& ct = {});
    static std::vector<Album> parseWhatsNewFeed(const nlohmann::json& data);
    // An artist's most recent releases from its overview (queryArtistOverview discography: the latest release and the
    // newest album / single), deduplicated. Used when the feed is unavailable and for artists the user plays but
    // doesn't follow. Releases without an artist list are credited to the artist. Throws ApiError.
    std::vector<Album> artistLatestReleases(const std::string& artistUri, const CT& ct = {});
    static std::vector<Album> parseArtistReleases(const nlohmann::json& data);
    // The queryArtistOverview `data` -> the artist page (artistPage() is this on the live answer): profile, avatar and
    // header image, verified, monthly listeners / followers / world rank / top cities, biography (plain text), external
    // links, the pick, top tracks, discography (popular releases, latest, albums / singles / compilations newest
    // first), appears on, featuring playlists, related artists. Missing parts stay empty.
    static ArtistPage parseArtistOverview(const nlohmann::json& data);
    // Every release of one part of an artist's discography, newest first and the first edition of each, in pages of 50
    // (queryArtistDiscographyAlbums / Singles / Compilations; queryArtistAppearsOn), at most `max`. Throws ApiError.
    std::vector<Album> artistReleases(const std::string& artistUri, ReleaseGroup group, int max = 300, const CT& ct = {});
    // One page of those answers (`data`) -> its releases; `total` (optional) receives the group's size.
    static std::vector<Album> parseArtistReleasePage(const nlohmann::json& data, ReleaseGroup group, int* total = nullptr);

    // ---- Concerts and pre-releases (spotify/Concerts.cpp) -------------------------------------------------------
    // The overview's concerts (artistUnion.goods.concerts {totalCount, items [{data: ConcertV2 {uri, title, festival,
    // startDateIsoString, location {city, name}}}]}) -> concerts, soonest first; `total` receives totalCount.
    static std::vector<Concert> parseOverviewConcerts(const nlohmann::json& artistUnion, int* total = nullptr);
    // The overview's announced release (artistUnion.preReleaseV2.data {__typename: "Album", uri, name, type, coverArt,
    // preReleaseEndDateTime {isoString}}, else the older preRelease {uri, releaseDate {isoString}, preReleaseContent
    // {name, type, coverArt, artists}}) -> the album (firstReleaseDate "YYYY-MM-DD") and `at` its ISO release time.
    // Empty id = none.
    static Album parseOverviewPreRelease(const nlohmann::json& artistUnion, std::string* at = nullptr);
    // All of an artist's concerts (the web player's "ArtistConcerts", {artistUri, geoHash: null, includeNearby}):
    // `concerts` (city only, no venue) and, with includeNearby, those near where Spotify places this connection
    // (`nearby`) with that place's name. Works with a logged-out token. Throws ApiError.
    struct ArtistConcerts {
        std::vector<Concert> concerts, nearby;
        std::string nearbyLocation;   // "İzmir" ("" = Spotify named none)
    };
    ArtistConcerts artistConcerts(const std::string& artistUri, bool includeNearby, const CT& ct = {});
    static ArtistConcerts parseArtistConcerts(const nlohmann::json& data);
    // One concert's ticket offers ("concert" {uri, authenticated}: data.concert.offers.items[{providerName, url,
    // availability}]), sold-out ones last; offers without an http(s) URL dropped. Throws ApiError.
    struct TicketOffer {
        std::string provider;   // "Ticketmaster", "Biletix"
        std::string url;
        bool soldOut = false;
    };
    std::vector<TicketOffer> concertOffers(const std::string& concertUri, const CT& ct = {});
    static std::vector<TicketOffer> parseConcertOffers(const nlohmann::json& data);

    static constexpr const char* kLikedSongsUri = "spotify:collection:tracks";

private:
    // Runs a persisted GraphQL query; returns the "data" object. Throws ApiError on non-2xx / GraphQL error.
    // The hash comes from HashRegistry by operation name; a rejected (purged) hash is healed from the live web
    // player and the request retried once. `acceptLanguage` (optional) localizes server-built strings such as
    // home shelf titles.
    nlohmann::json query(const std::string& operationName, const nlohmann::json& variables, const CT& ct,
                         const char* acceptLanguage = nullptr);
    // Liked Songs come from the REST endpoint (the fetchPlaylist GraphQL op rejects the collection URI).
    Page<Track> savedTracks(int offset, int limit, const CT& ct, Playlist* outMeta);
    // spclient.wg.spotify.com/playlist/v2 request (JSON in/out) with the web-player token. `path` starts with
    // "/". Throws ApiError on non-2xx; returns the parsed body (null when empty / not JSON).
    nlohmann::json playlistService(const char* method, const std::string& path, const nlohmann::json* body,
                                   const CT& ct);
    // Any spclient.wg.spotify.com request (absolute `url`) with the web-player headers; same contract as above.
    // `quietStatus`: a status that is an expected answer (404 "no lyrics"), not logged as a warning.
    // `acceptLanguage` (optional): the Accept-Language header.
    nlohmann::json spclient(const char* method, const std::string& url, const nlohmann::json* body, const CT& ct,
                            int quietStatus = 0, const char* acceptLanguage = nullptr);
    // POST image-upload.spotify.com/v4/playlist (the raw JPEG) -> its upload token. Throws ApiError.
    std::string uploadPlaylistImage(const std::vector<uint8_t>& jpeg, const CT& ct);
    // The raw rootlist (contents.items[] + metaItems[] with each playlist's length).
    nlohmann::json rootlist(const CT& ct);
    // POST /user/<username>/rootlist/changes with one delta of `ops`.
    void rootlistChanges(const nlohmann::json& ops, const CT& ct);
    // Every Spotify request goes through here (the test transport, else the shared one).
    YoutubeExplode::Http::HttpResponse send(const YoutubeExplode::Http::HttpRequest& request, const CT& ct);
    // After a 401: a newer token from the renewer ("" = none).
    std::string renewToken(const std::string& stale);

    mutable std::mutex mutex_;
    std::string accessToken_;
    std::string spDc_;
    std::string username_;
    std::function<std::string(const std::string&)> renew_;
    std::shared_ptr<YoutubeExplode::Http::IHttpClient> transport_;
};

// Spotify ids: the 22-character base62 id <-> the 32-hex-digit "gid" the metadata service uses. "" on invalid input.
std::string gidFromId(std::string_view base62);
std::string idFromGid(std::string_view hex);

} // namespace st::spotify
