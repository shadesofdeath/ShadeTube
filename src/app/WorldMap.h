#pragma once
// "Sanatçı dünya haritası" (İstatistikler, docs/DEVELOPMENT.md 3.94), the pure part:
// - the map: assets/maps/world.bin (Natural Earth's 1:110m countries, Antarctica left out, and the countries too small
//   for that scale as a point each; written by tools/worldmap.py), projected with Equal Earth, and hit testing on it;
// - the countries' names in the UI languages (assets/maps/countries.tsv, Natural Earth's names);
// - the artist -> country store (artist-countries.json, per PC): what MusicBrainz said about an artist, with the date;
// - listening time per country, from ListenStats' per-artist listening and the store.
// The app side (app/ArtistCountries: the lookups, the charts) and the view (app/WorldMapView) build on it.
//
// Standalone (core + catalog, with app/ListenStats): tests compile it directly. Not thread-safe except the embedded atlas
// and names, which are immutable once made.
#include "app/ListenStats.h"
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace st::app::worldmap {

// ---- The map ----------------------------------------------------------------------------------------------------------

// Projected map units: Equal Earth on a sphere of radius 1, x to the east, y to the SOUTH (screen order). The world
// spans x -2.71..2.71, y -1.32..1.32.
struct MapPoint {
    float x = 0, y = 0;
};
// Equal Earth (Šavrič, Patterson & Jenny 2018): equal-area, with the look of Robinson's projection.
MapPoint project(double lonDeg, double latDeg);

struct Country {
    std::string code;                              // ISO 3166-1 alpha-2; "" = land without a code (drawn, never colored)
    MapPoint label;                                // Natural Earth's label point (a point country is drawn there)
    std::vector<std::vector<MapPoint>> rings;      // closed implicitly; holes by the even-odd rule. Empty: a point
    MapPoint min, max;                             // bounds of the rings (the label point for a point country)
    bool isPoint() const { return rings.empty(); }
    bool contains(MapPoint p) const;               // even-odd over the rings (false for a point country)
};

class Atlas {
public:
    // world.bin; false (and an empty atlas) for a damaged or unknown file.
    bool parse(std::string_view bytes);
    const std::vector<Country>& countries() const { return countries_; }
    const Country* find(std::string_view code) const;
    MapPoint min() const { return min_; }          // bounds of everything (point countries included)
    MapPoint max() const { return max_; }
    size_t pointCount() const { return points_; }  // ring points in all
    // The country at `p`: the nearest point country within `pointRadius` (map units; only those `pointShown` accepts,
    // all when unset: they are drawn over the shapes), else a shape that contains it. nullptr: the sea, or land
    // without a code.
    const Country* hitTest(MapPoint p, float pointRadius = 0, const std::function<bool(const Country&)>& pointShown = {}) const;
    // The embedded atlas (res::load("maps/world.bin")), parsed on first use.
    static const Atlas& embedded();

private:
    std::vector<Country> countries_;
    std::unordered_map<std::string, size_t> byCode_;
    MapPoint min_, max_;
    size_t points_ = 0;
};

// ---- Names ----------------------------------------------------------------------------------------------------------

class CountryNames {
public:
    // countries.tsv: a header "code tr en de ..." then one country per line, tab-separated.
    bool parse(std::string_view tsv);
    // The name in `lang` (an i18n code: "tr", "en", ...; unknown or empty in the file -> English). "" = unknown code.
    std::wstring name(std::string_view code, std::string_view lang) const;
    size_t size() const { return names_.size(); }
    static const CountryNames& embedded();         // res::load("maps/countries.tsv")

private:
    std::vector<std::string> langs_;
    std::unordered_map<std::string, std::vector<std::wstring>> names_;
};
// The UI language's name of a country (the embedded table, i18n::code()), else the code itself.
std::wstring countryName(std::string_view code);

// A country code as the map uses it, from what MusicBrainz says: upper case, East Germany ("XG", "DD") as Germany;
// "" for codes that are no single place on today's map (worldwide "XW", Europe "XE", unknown "XU", the Soviet Union,
// Yugoslavia, Czechoslovakia, Serbia and Montenegro) and anything that is not two letters.
std::string mapCode(std::string_view code);

// ---- The artist -> country store (artist-countries.json, per PC) ------------------------------------------------------

struct CountryAnswer {
    std::string country;    // mapCode()'d; "" = MusicBrainz knows no country for it (or no such artist)
    std::string mbid;       // the MusicBrainz artist it is of ("" = none found)
    int64_t at = 0;         // unix seconds of the answer
};

class CountryStore {
public:
    static constexpr int64_t kKeep = 365 * 86'400;       // a found country is asked again after a year...
    static constexpr int64_t kKeepUnknown = 60 * 86'400; // ...an unknown one after two months
    static constexpr size_t kMaxEntries = 20'000;

    static std::string nameKey(std::string_view name);   // "n:" + the folded name; "" for an empty name
    static std::string keyOf(const catalog::ArtistRef& a);   // its id, else its name key

    // Stores an answer under the artist's id (when it has one) and its name: a name answer serves every credit of that
    // name; an id's answer fills the name only when the name has none yet (two artists may share a name).
    void set(const catalog::ArtistRef& a, CountryAnswer answer);
    const CountryAnswer* find(const catalog::ArtistRef& a) const;   // by id, then by name
    // Known and not due for another look (kKeep / kKeepUnknown).
    bool fresh(const catalog::ArtistRef& a, int64_t now) const;
    std::string countryOf(const catalog::ArtistRef& a) const;     // "" = unknown or not known yet
    size_t size() const { return map_.size(); }
    uint64_t revision() const { return revision_; }
    const std::unordered_map<std::string, CountryAnswer>& entries() const { return map_; }

    nlohmann::json toJson() const;                 // {"version":1,"artists":{key:{"c","m","t"}}}, newest kMaxEntries
    void fromJson(const nlohmann::json& j);        // tolerant: bad entries skipped
    bool load(const std::filesystem::path& file);  // false: no / unreadable file (the store starts empty)
    bool save(const std::filesystem::path& file) const;   // core/SafeFile (flushed, previous kept as .old)

private:
    std::unordered_map<std::string, CountryAnswer> map_;
    uint64_t revision_ = 1;
};

// ---- Listening per country ------------------------------------------------------------------------------------------

struct CountryArtist {
    catalog::ArtistRef artist;
    int64_t listenedMs = 0;
    int streams = 0;
};
struct CountryTotal {
    std::string code;
    int64_t listenedMs = 0;
    int streams = 0;
    std::vector<CountryArtist> artists;            // most time first
};
struct CountryListening {
    std::vector<CountryTotal> countries;           // most time first
    int64_t totalMs = 0;                           // every artist's time
    int64_t placedMs = 0;                          // ...of artists with a country on the map
    int64_t maxMs = 0;                             // the top country's
    size_t artists = 0, placedArtists = 0;         // artists with time / with a country
    size_t unknownArtists = 0;                     // asked, and MusicBrainz knows no country (or none on the map)
    const CountryTotal* find(std::string_view code) const;
};
// Groups the artists' listening (ListenStats::artistListening) by country. `countryOf` answers an artist's map code:
// a code; "" = not known yet; "-" = asked, none. Codes not on `atlas` count as unknown.
CountryListening aggregate(const std::vector<StatsArtist>& artists,
                           const std::function<std::string(const catalog::ArtistRef&)>& countryOf, const Atlas& atlas);

} // namespace st::app::worldmap
