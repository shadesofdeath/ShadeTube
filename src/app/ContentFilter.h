#pragma once
// İçerik filtreleri (Ayarlar › İçerik filtreleri): AI-generated music and explicit songs, on top of the kara liste
// (app/Blacklist). The pure part: the community list of AI-generated artists (parsing, its cache files, matching), the
// user's per-artist corrections and the policy every picker asks. The app side (app/ContentFilterUi.cpp) fetches the
// list, keeps the policy in step with Settings and wires the pickers, badges, menus and the settings rows.
//
// The list: CennoxX/spotify-ai-blocker's SpotifyAiArtists.csv (MIT; community submissions plus loved.music's
// hand-verified list and Zoundhub, both CC BY 4.0, and eye-wave's list, GPL-3.0; updated daily), else loved.music's CSV.
// Fetched from GitHub raw, kept in cache\ai-artists.txt, refreshed weekly; offline the last copy stays in use. It names
// Spotify artist profiles by id (names are not unique: AI projects often take a real artist's name).
//
// Matching an artist credit (aiVerdict):
// - the user's correction first ("Yapay zekâ değil" / "Yapay zekâ olarak işaretle"; by id, or by name when the ids come
//   from different catalogs or one has none: the kara liste's rule);
// - a Spotify artist: its id on the list, never its name (a real artist who shares a listed name stays clear);
// - an entry without an id (a list that names only) matches by name, like an id;
// - a credit from another catalog (YouTube Music, MusicBrainz, a local file: no Spotify id) with the name of a listed
//   artist is only a *weak* match (AiVerdict::Name), and only for names the list gives one profile (a name two listed
//   profiles share is common) of 3 letters or more. A weak match keeps a song out of what the app picks by itself and
//   nothing else: no badge, nothing hidden.
//
// The policy (Settings::aiFilter "off" / "mark" / "hide", Settings::skipExplicit):
// - automatic picks (radio, autoplay, smart shuffle, "Geliştir", the "Senin için" lists, Home's shelves, new releases)
//   leave out the kara liste, AI songs (weak matches too) while the AI filter is on, explicit songs while they are
//   skipped (keepOutOfPicks);
// - the player passes over the kara liste and skipped explicit songs by itself (skipsInPlayback); a row the user picks
//   still plays, as with the kara liste;
// - "İşaretle": AI songs and artists carry the badge (track rows, search, artist pages); "Gizle": search results and the
//   artist pages' lists leave them out (the badge stays elsewhere: the user's own lists).
//
// Standalone (core + catalog + app/Blacklist): tests compile it directly. State: UI thread only (parseAiList and the
// cache readers are pure and run anywhere).
#include "catalog/Models.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::filters {

// ---- The list ------------------------------------------------------------------------------------------------------

struct AiListSource {
    const char* name;      // shown in Ayarlar ("CennoxX/spotify-ai-blocker")
    const char* url;       // GitHub raw
    const char* licence;   // "MIT", "CC BY 4.0"
};
// Tried in order; the first that answers with a usable list wins.
const std::vector<AiListSource>& aiListSources();

using SpotifyId = std::array<char, 22>;

struct AiList {
    std::vector<SpotifyId> ids;           // sorted, unique: Spotify artist ids
    std::vector<std::string> weakNames;   // sorted folded names of id'd entries: unambiguous, 3+ letters (weak matches)
    std::vector<std::string> nameOnly;    // sorted folded names of entries without an id (they match by name)
    size_t entries = 0;                   // distinct entries read (ids + name-only)

    bool hasId(std::string_view spotifyArtistId) const;   // the bare base62 id
    bool hasWeakName(const std::string& folded) const;
    bool hasNameOnly(const std::string& folded) const;
    size_t memoryBytes() const;                           // approximate heap bytes
};

// Reads a list in any of the shapes the community lists use:
// - CSV with a header naming the columns ("artist,id"; also "name", "spotify_id", "artist_id", "spotify", "uri"),
//   quoted fields, a name with commas in an unquoted first column (the id is then the last field);
// - one Spotify artist link / URI / bare id per line (eye-wave's ai-list.txt; "#" / "!" comments);
// - JSON: Spicetify's trashbin ({"artists": {"spotify:artist:<id>": true}}), loved.music's ({"artists": [{"name",
//   "spotify": {"artistId"}}]}) or an array of such objects / strings.
// Rows it can't read are skipped (counted in `skipped`). Pure; any thread.
AiList parseAiList(std::string_view text, size_t* skipped = nullptr);
// "spotify:artist:<id>", "https://open.spotify.com/(intl-xx/)artist/<id>?si=…", a bare 22-character base62 id -> the
// id; anything else -> "".
std::string spotifyArtistId(std::string_view s);
// The fold of every name comparison: case, accents and the Turkish I folded (foldForSearch), whitespace trimmed and
// runs of it collapsed to one space.
std::string foldName(std::string_view name);

// What the cache keeps next to the list's text (cache\ai-artists.json).
struct AiListMeta {
    int64_t fetchedAt = 0;     // unix seconds of the copy in use (0 = none yet)
    int64_t checkedAt = 0;     // unix seconds of the last attempt (a failure waits kRetryAfter before the next)
    std::string source;        // AiListSource::name of the copy
    std::string etag;          // the source's ETag of the copy (an unchanged list answers 304)
    size_t entries = 0;
    std::string error;         // the last attempt's failure ("" = it worked)
};
inline constexpr int64_t kRefreshEvery = 7 * 86'400;   // weekly
inline constexpr int64_t kRetryAfter = 6 * 3'600;      // after a failed attempt
// A refresh is due: never fetched, or the copy is a week old and the last attempt is 6 h ago.
bool refreshDue(const AiListMeta& m, int64_t now);
// A fetched list replaces the one in use only when it isn't a broken / truncated answer: at least kMinEntries, and at
// least half the size of the copy in use.
inline constexpr size_t kMinEntries = 50;
bool acceptable(const AiList& fresh, size_t entriesInUse);

// The cache: <dir>/ai-artists.txt (the source's text) + <dir>/ai-artists.json (AiListMeta). Writes are atomic (a
// temporary file, then a replace).
bool saveAiListText(const std::filesystem::path& dir, std::string_view text);
std::optional<std::string> loadAiListText(const std::filesystem::path& dir);
bool saveAiListMeta(const std::filesystem::path& dir, const AiListMeta& m);
AiListMeta loadAiListMeta(const std::filesystem::path& dir);

// Fetching (worker thread). Each source is asked in turn, the one of the copy in use with its ETag (304: the copy is
// still current); the first acceptable list wins. `get` answers a GET (tests: canned answers); unset = the network.
struct HttpAnswer {
    int status = 0;         // 0: the request failed (see error)
    std::string body;
    std::string etag;
    std::string error;
};
using Getter = std::function<HttpAnswer(const std::string& url, const std::string& ifNoneMatch)>;
struct FetchResult {
    enum class Kind : uint8_t { Updated, Unchanged, Failed } kind = Kind::Failed;
    std::string text;                      // Updated: the list's text (for the cache)
    std::shared_ptr<const AiList> list;    // Updated: parsed
    AiListMeta meta;                       // what to store now (the attempt's time, the copy's facts or the error)
};
FetchResult fetchAiList(const AiListMeta& current, size_t entriesInUse, int64_t now, const Getter& get = {});

// ---- Matching ------------------------------------------------------------------------------------------------------

enum class AiVerdict : uint8_t {
    No,           // not on the list (or no list loaded)
    Name,         // weak: a credit without a Spotify id that shares a listed artist's (unambiguous) name
    Listed,       // the list names it (its Spotify id, or the name of an entry without an id)
    MarkedAi,     // the user marked it ("Yapay zekâ olarak işaretle")
    MarkedNotAi,  // the user cleared it ("Yapay zekâ değil"): wins over the list
};
inline bool certain(AiVerdict v) { return v == AiVerdict::Listed || v == AiVerdict::MarkedAi; }

void setAiList(std::shared_ptr<const AiList> list);   // nullptr = none
std::shared_ptr<const AiList> aiList();

AiVerdict aiVerdict(const catalog::ArtistRef& a);
AiVerdict listVerdict(const catalog::ArtistRef& a);           // the list alone (No / Name / Listed), no corrections
bool isAiArtist(const catalog::ArtistRef& a);                 // certain (Listed / MarkedAi)
bool isAiTrack(const catalog::Track& t);                      // one of its credits is certain
bool isAiCredit(const std::vector<catalog::ArtistRef>& a);    // the same for an album's / a card's artists
bool likelyAiTrack(const catalog::Track& t);                  // certain, or a weak name match

// ---- Corrections (content-filters.json) ----------------------------------------------------------------------------

struct Correction {
    std::string id;         // artist id ("" for a plain-text credit)
    std::string name;
    bool ai = false;        // true: marked AI; false: "not AI"
    int64_t at = 0;         // unix seconds
};
// Sets the user's verdict for an artist (replacing any correction that matches it); nullopt removes it (the list
// decides again).
void setCorrection(const catalog::ArtistRef& a, std::optional<bool> ai);
const std::vector<Correction>& corrections();   // newest first
// The store file (default <appData>/content-filters.json; tests: a temp file). Loads it; a damaged file is kept as
// .bad and never stops the app.
void setStoreFile(const std::filesystem::path& file);

// ---- Policy --------------------------------------------------------------------------------------------------------

enum class AiMode : uint8_t { Off, Mark, Hide };
AiMode aiModeFrom(std::string_view setting);   // "mark" / "hide"; anything else: Off
const char* aiModeName(AiMode m);              // "off" / "mark" / "hide"

struct Policy {
    AiMode ai = AiMode::Off;
    bool skipExplicit = false;   // "Müstehcen içerik: Atla"
    bool operator==(const Policy&) const = default;
};
void setPolicy(const Policy& p);   // notifies when it changed
const Policy& policy();

// What the pickers and lists ask (each includes the kara liste where the comment says so).
bool explicitSkipped(const catalog::Track& t);       // skipExplicit and the track is marked explicit
bool keepOutOfPicks(const catalog::Track& t);        // kara liste, AI (weak too) when on, skipped explicit
bool skipsInPlayback(const catalog::Track& t);       // kara liste, skipped explicit (the player's shouldSkip)
bool markAi(const catalog::Track& t);                // the badge: the AI filter is on and the song is AI (certain)
bool markAi(const catalog::ArtistRef& a);
bool hideAi(const catalog::Track& t);                // "Gizle" and the song is AI (search / artist pages)
bool hideAi(const catalog::ArtistRef& a);
bool hideAi(const std::vector<catalog::ArtistRef>& credits);
// Applies hideAi to a list in place; returns how many went.
size_t dropHidden(std::vector<catalog::Track>& tracks);
// "Gizle": search results without AI songs, albums and artists (the top result too when it was one of them).
void dropHidden(catalog::SearchResults& r);

// Automatic picks that are cards (Home's shelves, new releases, "Sana özel"): an AI credit (weak matches too) while the
// AI filter is on; a song card also by keepOutOfPicks. A card's artists: CardItem::artists (an artist card: itself).
bool likelyAiArtist(const catalog::ArtistRef& a);   // certain or a weak name match
bool keepOutOfPicks(const catalog::Album& a);
bool keepOutOfPicks(const catalog::Artist& a);
bool keepOutOfPicks(const catalog::CardItem& it);
template <class T>
size_t dropKeptOut(std::vector<T>& v) {
    const size_t before = v.size();
    std::erase_if(v, [](const T& x) { return keepOutOfPicks(x); });
    return before - v.size();
}

// Bumps whenever the list, the corrections, the policy or the kara liste change (views that cache a verdict compare it).
uint64_t revision();
void onChanged(std::function<void()> fn);   // after a change of the list, the corrections or the policy (UI thread)

} // namespace st::app::filters
