#pragma once
// Concerts and upcoming releases in the app (docs/DEVELOPMENT.md, "Concerts and upcoming releases"; the model is
// app/ArtistEvents):
//   * the scan: twice a day the artists played most and followed (at most 30) are looked up in Spotify's public artist
//     overview - their concerts (date, city, venue) and an announced release with its countdown. Logged out it uses
//     the web player's logged-out token, so YouTube Music / MusicBrainz users get it too (their artists are matched
//     by MusicBrainz' Spotify link, else by exact name). MusicBrainz' announced release groups of MusicBrainz artists
//     join the "Yakında" list. Answers are cached (paths::cacheDir()/artist-events.json, 12 h per artist); failures
//     back off quietly and nothing shows.
//   * Home: "Yakınındaki konserler" (shelf id "concerts": the scanned artists' concerts in the cities of the setting,
//     else where Spotify places the connection) and "Yakında" (shelf id "upcoming").
//   * the artist page: a "Konserler" section (date, venue, city; a click opens the ticket seller, several sellers a
//     menu) and the announced release as a featured card with its countdown.
//   * Ayarlar > Bağlantılar: the on/off switch and the cities.
// Dev: SHADETUBE_SPOTIFY_DEMO=<folder> with artist-events.json (the cache's format) shows those shelves without a scan.
#include "app/ArtistEvents.h"
#include "core/Async.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace st::ui {
class Column;
class Widget;
}

namespace st::app {

// The Home shelves' stable ids.
inline constexpr const char* kConcertsShelfId = "concerts";
inline constexpr const char* kUpcomingShelfId = "upcoming";

// What the shelves show changed (a scan, an artist page, the cities). UI thread.
void subscribeArtistEvents(Lifetime::Ref owner, std::function<void()> fn);

// The Home shelves (nothing when off or empty). `makeRow`: the page's shelf factory (home::shelfRow).
void addNearbyConcertsShelf(ui::Column* c, const std::function<ui::Widget*(ui::Column*)>& makeRow);
void addUpcomingShelf(ui::Column* c, const std::function<ui::Widget*(ui::Column*)>& makeRow);

// The artist page. addArtistConcerts: the "Konserler" section - at once for a Spotify page (its overview has them),
// else filled in when the artist's Spotify overview answers (cached); nothing when there are none or it is off. A
// Spotify page's concerts and announced release also refresh the scan's cache.
void addArtistConcerts(ui::Column* c, const catalog::ArtistPage& page);
// The announced release of the page for its featured card: label ("YAKINDA · 12 ARA 2026"), title, a line with the
// kind and the countdown, the cover and what a click opens. nullopt = none (or off).
struct UpcomingCard {
    std::wstring label, title, subtitle;
    std::vector<catalog::Image> images;
    std::function<void()> open;
};
std::optional<UpcomingCard> artistUpcomingCard(const catalog::ArtistPage& page);

// "Konser şehirleri" and the on/off switch (Ayarlar > Bağlantılar).
void buildArtistEventsRows(ui::Column* c, const std::function<void()>& rebuild);

} // namespace st::app
