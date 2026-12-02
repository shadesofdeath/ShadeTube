#pragma once
// Concerts and upcoming releases (docs/DEVELOPMENT.md, "Concerts and upcoming releases"). This part is the model: the
// per-artist answers the scan keeps (concerts and an announced release from Spotify's artist overview, which also
// answers a logged-out token), the on-disk cache (paths::cacheDir()/artist-events.json), the location filter of
// "Yakınındaki konserler", the "Yakında" list, MusicBrainz' announced release groups, dates and countdowns. The scan,
// the Home shelves, the artist page's sections and the settings live in app/ArtistEventsUi.cpp.
//
// Standalone (tests/artistinfo compiles it): catalog models, lyrics::foldTitle, app/NewReleases' day numbers,
// nlohmann::json and the standard library only.
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::events {

// ---- Time -------------------------------------------------------------------------------------------------------------
// Unix seconds of an ISO 8601 time: "2026-12-20T21:00+03:00", "2026-12-10T21:00:00Z", "2026-12-20T21:00" (no offset:
// UTC), "2026-12-10" (midnight UTC). -1 when malformed.
int64_t isoToUnix(std::string_view iso);
// What is left until `seconds` from now, for a countdown: whole days, then hours and minutes.
struct Countdown {
    int64_t days = 0, hours = 0, minutes = 0;
};
Countdown countdown(int64_t seconds);

// ---- Location ---------------------------------------------------------------------------------------------------------
// A city name folded for comparing: lower case, accents and Turkish ı / İ folded, punctuation out ("İstanbul" =
// "Istanbul" = "istanbul").
std::string foldCity(std::string_view city);
// The same folding for an artist's name (a name -> Spotify id lookup matches only this exactly).
inline std::string foldName(std::string_view name) { return foldCity(name); }
// The "Konser şehirleri" setting ("İstanbul, İzmir"; commas or semicolons) -> folded cities, each once.
std::vector<std::string> parseCities(std::string_view setting);
// The concert is in one of these (folded) cities.
bool inCities(const catalog::Concert& c, const std::vector<std::string>& cities);

// ---- The scan's cache -------------------------------------------------------------------------------------------------
struct ArtistEntry {
    std::string id;                        // "spotify:artist:<id>"
    std::string name;
    std::vector<catalog::Image> images;    // the avatar
    std::vector<catalog::Concert> concerts;   // soonest first (the overview's first ten)
    int concertsTotal = 0;                 // how many there are in all (0 = the list is all)
    catalog::Album upcoming;               // empty id = none
    std::string upcomingAt;                // ISO release time
    int64_t fetchedAt = 0;                 // unix seconds
};
// An ArtistEntry from an artist page (Spotify's overview parsed): concerts, the announced release, name and avatar.
ArtistEntry entryFrom(const catalog::ArtistPage& page, int64_t now);

struct Store {
    int64_t scannedAt = 0;                 // unix seconds of the last finished scan (0 = never)
    int64_t retryAt = 0;                   // no scan before this (rate limit / failure back-off)
    std::string autoCity;                  // where Spotify places this connection ("İzmir"; "" = unknown)
    std::vector<ArtistEntry> artists;      // the scanned artists (and artist pages looked at), newest scan first
    // Open-catalog artists by folded name -> their Spotify id ("" = searched, none found) and when that was asked.
    std::map<std::string, std::pair<std::string, int64_t>> spotifyIds;
    std::vector<catalog::Album> mbUpcoming;   // MusicBrainz' announced release groups of the played artists
    const ArtistEntry* find(const std::string& id) const;
    void put(ArtistEntry e);               // replaces the entry with that id (or adds it at the front)
};
inline constexpr size_t kMaxEntries = 80;          // entries kept (oldest dropped)
inline constexpr int64_t kEntryTtlSec = 12 * 3600; // an artist's answer is fresh this long
inline constexpr int64_t kNameTtlSec = 30 * 24 * 3600;   // a name -> Spotify id lookup is kept this long
nlohmann::json toJson(const Store& s);
Store storeFromJson(const nlohmann::json& j);
Store load(const std::filesystem::path& file);                  // empty Store when missing / unreadable
bool save(const Store& s, const std::filesystem::path& file);   // write-then-rename

// ---- What the shelves show --------------------------------------------------------------------------------------------
struct NearbyConcert {
    catalog::Concert concert;
    std::string artistId, artistName;
    std::vector<catalog::Image> images;
    int64_t when = 0;                      // unix seconds
};
// The scanned artists' concerts in `cities` (folded) that have not started yet (`now`), soonest first, each concert
// once (several scanned artists on one bill), at most `max`.
std::vector<NearbyConcert> nearby(const Store& s, const std::vector<std::string>& cities, int64_t now, size_t max = 20);

struct UpcomingRelease {
    catalog::Album album;                  // a Spotify album / MusicBrainz release group
    std::string at;                        // ISO release time or date
    int64_t when = 0;                      // unix seconds (a bare date: midnight UTC)
};
// A release date that is still ahead of `today` (a day number, NewReleases.h): a full date after today, "YYYY-MM"
// after this month, "YYYY" after this year (MusicBrainz' partial dates).
bool dateAhead(const std::string& date, int64_t today);
// A day number (NewReleases.h) as an ISO date ("2026-12-03").
std::string isoDay(int64_t day);
// The scanned artists' announced releases (Spotify) and MusicBrainz' announced release groups, not out yet, soonest
// first; one per title + main artist (the Spotify one wins), at most `max`.
std::vector<UpcomingRelease> upcoming(const Store& s, int64_t now, int64_t today, size_t max = 20);
// An artist page's announced release: the source's own (Spotify), else the nearest release group of its discography
// dated ahead of `today` (MusicBrainz lists announced ones). nullopt = none.
std::optional<UpcomingRelease> upcomingOf(const catalog::ArtistPage& page, int64_t today);

} // namespace st::app::events
