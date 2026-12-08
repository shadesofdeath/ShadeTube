#pragma once
// Upcoming releases in the app (docs/DEVELOPMENT.md, "Concerts and upcoming releases"; the model is app/ArtistEvents):
//   * the scan: twice a day MusicBrainz is asked for the announced release groups of the artists played most and
//     followed (MusicBrainz artists only, at most 30). Answers are cached (paths::cacheDir()/artist-events.json);
//     a failure backs off quietly and nothing shows.
//   * Home: "Yakında" (shelf id "upcoming").
//   * the artist page: its announced release (the nearest release group of its discography dated ahead of today) as a
//     featured card with its countdown.
//   * Ayarlar > Bağlantılar: the on/off switch.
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

// The Home shelf's stable id.
inline constexpr const char* kUpcomingShelfId = "upcoming";

// What the shelf shows changed (a scan, the switch). UI thread.
void subscribeArtistEvents(Lifetime::Ref owner, std::function<void()> fn);

// The Home shelf (nothing when off or empty). `makeRow`: the page's shelf factory (home::shelfRow).
void addUpcomingShelf(ui::Column* c, const std::function<ui::Widget*(ui::Column*)>& makeRow);

// The artist page's announced release for its featured card: label ("YAKINDA · 12 ARA 2026"), title, a line with the
// kind and the countdown, the cover and what a click opens. nullopt = none (or off).
struct UpcomingCard {
    std::wstring label, title, subtitle;
    std::vector<catalog::Image> images;
    std::function<void()> open;
};
std::optional<UpcomingCard> artistUpcomingCard(const catalog::ArtistPage& page);

// The on/off switch (Ayarlar > Bağlantılar; `rebuild` is not needed: the row never changes the page).
void buildArtistEventsRows(ui::Column* c, const std::function<void()>& rebuild);

} // namespace st::app
