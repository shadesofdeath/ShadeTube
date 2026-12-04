#pragma once
// "Sanatçı dünya haritası" (İstatistikler, docs/DEVELOPMENT.md 3.94), the app side: which country the artists of the
// listening history are from (MusicBrainz, in the background), and what a country's listeners play ("Bu ülkeden
// keşfet"). The pure part (the map, the store, the aggregation) is app/WorldMap; the view is app/WorldMapView.
//
// Lookups: only artists of the history, asked by the statistics page when it shows the map (want(), most listened
// first), never while a private session runs. One artist at a time through mb::artistCountry (MusicBrainz' 1 request/s
// pacing): back to back while the map is on screen, one every 20 s otherwise; a failure waits 5 minutes. Answers go
// to artist-countries.json (per PC) with their date: a country is asked again after a year, "unknown" after two
// months. Nothing is queued at start: an artist is looked up only after the map asked for it.
//
// Discover: YouTube Music's charts of the country (top artists and chart playlists, about 70 countries), else
// MusicBrainz' artists of that country ranked by tag votes (mb::countryArtists). UI thread.
#include "catalog/Models.h"
#include "core/Async.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace st::app::countries {

// An artist's map code: "TR"; "" = not known yet; "-" = asked, MusicBrainz knows none (or none on today's map).
std::string countryOf(const catalog::ArtistRef& a);
uint64_t revision();                                             // bumps when an answer changes a country
// New answers (coalesced: at most one call per housekeeping tick; dies with `owner`).
void subscribe(Lifetime::Ref owner, std::function<void()> fn);

// Queues lookups for these artists (the most listened first: the order given), those not known yet or due again.
void want(const std::vector<catalog::ArtistRef>& artists);
// A map view came / went (counted): while one is shown, lookups go back to back, else one every 20 s.
void mapShown(bool shown);
size_t pending();                                                // artists queued or being looked up
bool loaded();                                                   // the store has been read

// "Bu ülkeden keşfet".
struct Discover {
    std::string code;
    std::vector<catalog::CardItem> artists;      // chart artists (ytm:artist:…), or MusicBrainz' (id = MBID)
    std::vector<catalog::CardItem> playlists;    // chart playlists (YouTube Music)
    bool musicBrainz = false;                    // no chart for the country: MusicBrainz' artists
};
// Done on the UI thread (dropped with `owner`). Answers are kept for the session.
void discover(const std::string& code, Lifetime::Ref owner, std::function<void(Result<Discover>)> done);
const Discover* discovered(const std::string& code);            // the session's answer, if any

void init();   // from initListenStats(): loads the store, registers housekeeping / persist

} // namespace st::app::countries
