// worldmap_test: the statistics' world map ("Sanatçı dünya haritası", app/WorldMap + the MusicBrainz / YouTube Music
// parts it uses), offline:
//   area        an area's country: ISO 3166-1 (a country), ISO 3166-2 (a subdivision: "GB-ENG" -> GB), a city through
//               its "part of" chain (one lookup, two lookups, a loop, a failed lookup), an artist's own "country"
//               first; the search hit picked for a name (votes, a lone exact name, namesakes without votes); mapCode
//   asset       world.bin / countries.tsv load from the embedded assets (as the app reads them), every country has a
//               non-empty shape (or is a point country), codes are unique, every country has a name in all 12 UI
//               languages, the files stay small; damaged files are refused
//   projection  Equal Earth's known values, hit testing at known places (Ankara, Erzurum, Paris, New York, Tokyo,
//               Buenos Aires, Johannesburg / Maseru: a country in a hole of another, Malta: a point country) and in
//               the sea (none)
//   aggregation listening per country for 7 / 30 days / all time and a local year (ListenStats::artistListening +
//               aggregate): first artists only, totals, order, top artist, unknown / not yet known artists, codes off
//               the map, the current play
//   cache       the artist -> country store: id / name keys, namesakes, freshness of found and unknown answers, the
//               JSON and file round trip (SafeFile), damaged entries
//   charts      YouTube Music's charts of a country (artists, chart playlists), a country it has none for (global,
//               read from the picker's form keys in any UI language); MusicBrainz' artists of a country by tag votes
#include "app/ListenStats.h"
#include "app/WorldMap.h"
#include "core/Resources.h"
#include "musicbrainz/Parse.h"
#include "ytmusic/Parse.h"

#include "../TestEnv.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
namespace fs = std::filesystem;
namespace wm = st::app::worldmap;
using json = nlohmann::json;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

static json fixture(const char* name) {
    std::ifstream f(fs::path(WORLDMAP_FIXTURES) / name, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return json::parse(ss.str(), nullptr, false);
}

// ---- area -> country -----------------------------------------------------------------------------------------------

static void testArea() {
    std::printf("area\n");
    using namespace st::mb::detail;
    // A country, a subdivision, a city (no codes).
    CHECK(areaCountryCode(json::parse(R"({"name":"United Kingdom","iso-3166-1-codes":["GB"]})")) == "GB");
    CHECK(areaCountryCode(json::parse(R"({"name":"England","iso-3166-2-codes":["GB-ENG"]})")) == "GB");
    CHECK(areaCountryCode(json::parse(R"({"name":"Erzurum","iso-3166-2-codes":["tr-25"]})")) == "TR");
    CHECK(areaCountryCode(json::parse(R"({"name":"London","type":"City"})")).empty());
    CHECK(areaCountryCode(json::parse(R"({"iso-3166-2-codes":["X"],"iso-3166-1-codes":["1"]})")).empty());
    CHECK(areaCountryCode(json()).empty());

    // An artist: its own "country" first, else its area's codes (a lookup has them; a search hit does not).
    CHECK(artistCountryCode(json::parse(R"({"country":"TR","area":{"iso-3166-1-codes":["DE"]}})")) == "TR");
    CHECK(artistCountryCode(json::parse(R"({"area":{"iso-3166-2-codes":["US-CA"]}})")) == "US");
    CHECK(artistCountryCode(json::parse(R"({"area":{"id":"x","type":"City","name":"London"}})")).empty());

    // A city whose subdivision has an ISO 3166-2 code: one lookup (London -> England GB-ENG, a real answer).
    const json london = fixture("area_london.json");
    CHECK(london.is_object());
    CHECK(str(parentArea(london), "name") == "England");
    int lookups = 0;
    auto byId = [&](std::map<std::string, json> areas) {
        return [&lookups, areas](const std::string& id) -> std::optional<json> {
            ++lookups;
            const auto it = areas.find(id);
            if (it == areas.end()) return std::nullopt;
            return it->second;
        };
    };
    const json londonHit = json::parse(R"({"id":"f03d09b3-39dc-4083-afd6-159e3f0d462f","type":"City","name":"London"})");
    CHECK(resolveAreaCountry(londonHit, byId({{"f03d09b3-39dc-4083-afd6-159e3f0d462f", london}})) == "GB");
    CHECK(lookups == 1);
    // A subdivision known only by id in a search hit: its own lookup carries the code (Erzurum, TR-25).
    lookups = 0;
    const json erzurum = fixture("area_erzurum.json");
    CHECK(resolveAreaCountry(json::parse(R"({"id":"819882a3-d10a-4363-a593-ba31a39b3152","type":"Subdivision"})"),
                             byId({{"819882a3-d10a-4363-a593-ba31a39b3152", erzurum}})) == "TR");
    CHECK(lookups == 1);
    // A district in a city in a subdivision without codes in a country: three lookups up the chain.
    lookups = 0;
    const std::map<std::string, json> chain = {
        {"d", json::parse(R"({"id":"d","name":"Kadıköy","relations":[{"type":"part of","direction":"backward","area":{"id":"c","name":"Istanbul"}}]})")},
        {"c", json::parse(R"({"id":"c","name":"Istanbul","relations":[{"type":"part of","direction":"forward","area":{"id":"d"}},
                               {"type":"part of","direction":"backward","area":{"id":"s","name":"Region"}}]})")},
        {"s", json::parse(R"({"id":"s","name":"Region","relations":[{"type":"part of","direction":"backward","area":{"id":"tr","name":"Türkiye","iso-3166-1-codes":["TR"]}}]})")},
    };
    CHECK(resolveAreaCountry(json::parse(R"({"id":"d"})"), byId(chain)) == "TR");
    CHECK(lookups == 3);
    // Too far up (maxSteps), a loop, a failed lookup, no id: nothing.
    lookups = 0;
    CHECK(resolveAreaCountry(json::parse(R"({"id":"d"})"), byId(chain), 2).empty());
    CHECK(lookups == 2);
    const std::map<std::string, json> loop = {
        {"a", json::parse(R"({"id":"a","relations":[{"type":"part of","direction":"backward","area":{"id":"b"}}]})")},
        {"b", json::parse(R"({"id":"b","relations":[{"type":"part of","direction":"backward","area":{"id":"a"}}]})")},
    };
    lookups = 0;
    CHECK(resolveAreaCountry(json::parse(R"({"id":"a"})"), byId(loop), 10).empty());
    CHECK(lookups == 2);
    CHECK(resolveAreaCountry(json::parse(R"({"id":"missing"})"), byId({})).empty());
    CHECK(resolveAreaCountry(json::parse(R"({"name":"no id"})"), byId({})).empty());

    // Picking the artist for a name: real search answers (Coldplay: GB; Tarkan: TR, not the namesakes or his
    // birthplace in Germany).
    const json coldplay = pickArtistHit(fixture("search_coldplay.json"), "coldplay");
    CHECK(str(coldplay, "id") == "cc197bad-dc9c-440d-a5b5-d52ba2e14234");
    CHECK(artistCountryCode(coldplay) == "GB");
    const json tarkan = pickArtistHit(fixture("search_tarkan.json"), "Tarkan");
    CHECK(str(tarkan, "id") == "4ec2451d-ed0c-4273-b683-4c1312df25fd");
    CHECK(artistCountryCode(tarkan) == "TR");
    // The most tag votes among exact names; a lone exact name without votes; namesakes without votes: none.
    const json votes = json::parse(R"({"artists":[
        {"id":"1","name":"Nova","score":100,"tags":[{"count":1}]},
        {"id":"2","name":"NOVA","score":98,"tags":[{"count":4},{"count":2}]},
        {"id":"3","name":"Nova Nova","score":95,"tags":[{"count":40}]}]})");
    CHECK(str(pickArtistHit(votes, "nova"), "id") == "2");
    CHECK(str(pickArtistHit(json::parse(R"({"artists":[{"id":"9","name":"Sezen Aksu","score":100},
        {"id":"8","name":"Sezen","score":80}]})"), "Sezen Aksu"), "id") == "9");
    CHECK(pickArtistHit(json::parse(R"({"artists":[{"id":"1","name":"Nova","score":100},{"id":"2","name":"Nova","score":100}]})"),
                        "Nova").is_null());
    CHECK(pickArtistHit(json::parse(R"({"artists":[{"id":"1","name":"Nova","score":60}]})"), "Nova").is_null());
    CHECK(pickArtistHit(json::parse(R"({"artists":[]})"), "").is_null());

    // Codes the map uses.
    CHECK(wm::mapCode("tr") == "TR");
    CHECK(wm::mapCode("GB") == "GB");
    CHECK(wm::mapCode("XG") == "DE");
    CHECK(wm::mapCode("DD") == "DE");
    CHECK(wm::mapCode("XW").empty());
    CHECK(wm::mapCode("XE").empty());
    CHECK(wm::mapCode("SU").empty());
    CHECK(wm::mapCode("YU").empty());
    CHECK(wm::mapCode("T").empty());
    CHECK(wm::mapCode("T1").empty());
    CHECK(wm::mapCode("").empty());
}

// ---- the asset --------------------------------------------------------------------------------------------------------

static void testAsset() {
    std::printf("asset\n");
    const std::string_view bin = res::load(L"maps/world.bin");
    const std::string_view tsv = res::load(L"maps/countries.tsv");
    CHECK(!bin.empty());
    CHECK(!tsv.empty());
    CHECK(bin.size() + tsv.size() < 150 * 1024);
    const auto& atlas = wm::Atlas::embedded();
    CHECK(atlas.countries().size() > 200);
    CHECK(atlas.pointCount() > 5000);
    std::map<std::string, int> codes;
    size_t shapes = 0, points = 0, nameless = 0;
    for (const auto& c : atlas.countries()) {
        if (c.code.empty()) {
            ++nameless;   // land without an ISO code (N. Cyprus, Somaliland): drawn, never colored
        } else {
            ++codes[c.code];
        }
        if (c.isPoint()) {
            ++points;
            CHECK(!c.code.empty());
            continue;
        }
        ++shapes;
        size_t n = 0;
        for (const auto& ring : c.rings) {
            CHECK(ring.size() >= 3);
            n += ring.size();
        }
        CHECK(n >= 3);
        CHECK(c.min.x < c.max.x && c.min.y < c.max.y);
    }
    for (const auto& [code, n] : codes) {
        if (n != 1) std::printf("  duplicate %s\n", code.c_str());
        CHECK(n == 1);
    }
    std::printf("  %zu countries: %zu shapes, %zu points, %zu without a code; %zu ring points; %zu + %zu bytes\n",
                atlas.countries().size(), shapes, points, nameless, atlas.pointCount(), bin.size(), tsv.size());
    CHECK(nameless <= 3);
    CHECK(atlas.find("TR") && !atlas.find("TR")->isPoint());
    CHECK(atlas.find("MT") && atlas.find("MT")->isPoint());   // Malta: too small for 1:110m
    CHECK(atlas.find("SG") && atlas.find("BB"));              // Singapore, Barbados
    CHECK(!atlas.find("AQ"));                                 // Antarctica is left out
    CHECK(atlas.min().x > -2.8f && atlas.max().x < 2.8f && atlas.min().y > -1.4f && atlas.max().y < 1.4f);

    // Every country has a name in every UI language.
    const auto& names = wm::CountryNames::embedded();
    CHECK(names.size() >= codes.size());
    for (const auto& [code, n] : codes)
        for (const char* lang : {"tr", "en", "de", "es", "fr", "pt", "ru", "uk", "id", "ja", "ko", "zh"}) {
            const std::wstring name = names.name(code, lang);
            if (name.empty()) std::printf("  no %s name for %s\n", lang, code.c_str());
            CHECK(!name.empty());
        }
    CHECK(names.name("TR", "tr") == L"Türkiye");
    CHECK(names.name("DE", "de") == L"Deutschland");
    CHECK(names.name("JP", "ja") == L"日本");
    CHECK(names.name("CN", "zh") == L"中国" && names.name("HK", "zh") == L"香港");   // CLDR's, and short
    CHECK(names.name("CN", "tr") == L"Çin");          // the short name, not the formal one
    CHECK(names.name("TR", "xx") == L"Turkey");       // unknown language: English
    CHECK(names.name("ZZ", "tr").empty());

    // Damaged files are refused.
    wm::Atlas bad;
    CHECK(!bad.parse(""));
    CHECK(!bad.parse("STWM"));
    CHECK(!bad.parse(std::string(bin.substr(0, bin.size() / 2))));
    std::string wrongVersion(bin);
    wrongVersion[4] = 2;
    CHECK(!bad.parse(wrongVersion));
    CHECK(bad.countries().empty());
    wm::CountryNames badNames;
    CHECK(!badNames.parse("nonsense\nTR\tx\n"));
    CHECK(badNames.parse("code\ttr\ten\r\nTR\tTürkiye\tTurkey\r\nXX\n"));
    CHECK(badNames.name("TR", "en") == L"Turkey");
}

// ---- projection and hit testing --------------------------------------------------------------------------------------

static void testProjection() {
    std::printf("projection\n");
    const auto o = wm::project(0, 0);
    CHECK(std::abs(o.x) < 1e-6f && std::abs(o.y) < 1e-6f);
    const auto east = wm::project(180, 0);
    CHECK(std::abs(east.x - 2.7066f) < 0.001f);          // Equal Earth's half width at the equator (R = 1)
    const auto north = wm::project(0, 90);
    CHECK(std::abs(north.y + 1.3173f) < 0.001f);         // its half height, north up (y grows southwards)
    CHECK(wm::project(0, -45).y > 0 && wm::project(-90, 0).x < 0);
    // Equal-area: a 10 x 10 degree cell has about the same area near the equator and at 60 degrees, times cos(lat).
    auto cell = [](double lon, double lat) {
        const auto a = wm::project(lon, lat), b = wm::project(lon + 1, lat), c = wm::project(lon, lat + 1);
        return std::abs((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x));
    };
    const double ratio = cell(10, 60) / cell(10, 0);
    CHECK(std::abs(ratio - std::cos(60.5 * 3.14159265358979 / 180)) < 0.02);

    const auto& atlas = wm::Atlas::embedded();
    auto at = [&](double lon, double lat, float radius = 0) {
        const auto* c = atlas.hitTest(wm::project(lon, lat), radius);
        return c ? c->code : std::string("-");
    };
    CHECK(at(32.85, 39.93) == "TR");      // Ankara
    CHECK(at(41.27, 39.9) == "TR");       // Erzurum
    CHECK(at(2.35, 48.86) == "FR");       // Paris
    CHECK(at(-74.0, 40.75) == "US");      // New York
    CHECK(at(-99.13, 19.43) == "MX");     // Mexico City
    CHECK(at(139.69, 35.69) == "JP");     // Tokyo
    CHECK(at(-58.38, -34.6) == "AR");     // Buenos Aires
    CHECK(at(37.62, 55.75) == "RU");      // Moscow
    CHECK(at(151.21, -33.87) == "AU");    // Sydney
    CHECK(at(28.04, -26.2) == "ZA");      // Johannesburg
    CHECK(at(28.23, -29.6) == "LS");      // Lesotho, inside a hole of South Africa
    CHECK(at(-40, 30) == "-");            // the Atlantic
    CHECK(at(-150, 0) == "-");            // the Pacific
    CHECK(at(80, -20) == "-");            // the Indian Ocean
    // Malta is a point country: hit within the radius, not without it (it is sea at 1:110m).
    CHECK(at(14.4, 35.9) == "-");
    CHECK(at(14.4, 35.9, 0.03f) == "MT");
    // Only the points that are shown: one that isn't leaves the place to what is under it (the sea here).
    const auto* none = atlas.hitTest(wm::project(14.4, 35.9), 0.03f, [](const wm::Country& c) { return c.code != "MT"; });
    CHECK(none == nullptr || none->code != "MT");
    // Country::contains agrees with hitTest; the bounds hold every ring point.
    const auto* tr = atlas.find("TR");
    CHECK(tr && tr->contains(wm::project(32.85, 39.93)) && !tr->contains(wm::project(2.35, 48.86)));
}

// ---- aggregation ----------------------------------------------------------------------------------------------------

static catalog::Track track(std::string id, std::string name, std::vector<catalog::ArtistRef> artists, int durationMs = 200'000) {
    catalog::Track t;
    t.id = std::move(id);
    t.name = std::move(name);
    t.artists = std::move(artists);
    t.durationMs = durationMs;
    return t;
}

static void testAggregation() {
    std::printf("aggregation\n");
    constexpr int64_t kNow = 1'796'000'000;   // 2026-11-29 (UTC)
    constexpr int64_t kDay = 86'400;
    ListenStats s(g_dir / "agg" / "listening.json");
    const catalog::ArtistRef tarkan{"spotify:artist:tarkan", "Tarkan"}, sezen{"", "Sezen Aksu"}, coldplay{"cc197bad", "Coldplay"},
        adele{"", "Adele"}, mystery{"", "Nobody Knows"}, pending{"", "Not Asked Yet"}, soviet{"", "Kino"};
    // Two days ago, 20 days ago, 200 days ago.
    s.addPlay(track("t1", "Şımarık", {tarkan}), kNow - 2 * kDay, 180'000);
    s.addPlay(track("t1", "Şımarık", {tarkan}), kNow - 20 * kDay, 200'000);
    s.addPlay(track("t2", "Gülümse", {sezen}), kNow - 2 * kDay, 100'000);
    s.addPlay(track("t3", "Yellow", {coldplay, adele}), kNow - 3 * kDay, 240'000);   // Adele gets nothing: first artist
    s.addPlay(track("t4", "Hello", {adele}), kNow - 20 * kDay, 300'000);
    s.addPlay(track("t4", "Hello", {adele}), kNow - 200 * kDay, 300'000);
    s.addPlay(track("t5", "Who", {mystery}), kNow - 2 * kDay, 60'000);
    s.addPlay(track("t6", "Soon", {pending}), kNow - 2 * kDay, 50'000);
    s.addPlay(track("t7", "Gruppa krovi", {soviet}), kNow - 3 * kDay, 20'000);   // a short play: time, no stream
    const std::map<std::string, std::string> answers = {
        {"Tarkan", "TR"}, {"Sezen Aksu", "TR"}, {"Coldplay", "GB"}, {"Adele", "GB"}, {"Nobody Knows", "-"}, {"Kino", "SU"}};
    auto countryOf = [&](const catalog::ArtistRef& a) -> std::string {
        const auto it = answers.find(a.name);
        if (it == answers.end()) return {};
        return it->second == "-" ? it->second : wm::mapCode(it->second).empty() ? "-" : wm::mapCode(it->second);
    };
    const auto& atlas = wm::Atlas::embedded();

    // Last 7 days.
    {
        const auto artists = s.artistListening(StatsPeriod::Week, kNow);
        int64_t sum = 0;
        for (const auto& a : artists) sum += a.listenedMs;
        CHECK(sum == 180'000 + 100'000 + 240'000 + 60'000 + 50'000 + 20'000);
        CHECK(!artists.empty() && artists.front().artist.name == "Coldplay");   // most time first
        const auto l = wm::aggregate(artists, countryOf, atlas);
        CHECK(l.totalMs == sum);
        CHECK(l.countries.size() == 2);
        CHECK(l.countries.size() == 2 && l.countries[0].code == "TR" && l.countries[0].listenedMs == 280'000);
        CHECK(l.countries.size() == 2 && l.countries[1].code == "GB" && l.countries[1].listenedMs == 240'000);
        CHECK(l.maxMs == 280'000);
        CHECK(l.placedMs == 520'000);
        CHECK(l.artists == 6);            // Tarkan, Sezen, Coldplay, Nobody, Not Asked, Kino
        CHECK(l.placedArtists == 3);
        CHECK(l.unknownArtists == 2);     // asked and none; a code that is no place today (SU)
        const auto* tr = l.find("TR");
        CHECK(tr && tr->artists.size() == 2 && tr->artists[0].artist.name == "Tarkan");   // the top artist first
        CHECK(tr && tr->streams == 2);
        const auto* gb = l.find("GB");
        CHECK(gb && gb->artists.size() == 1 && gb->artists[0].artist.name == "Coldplay");
        CHECK(!l.find("US"));
    }
    // Last 30 days: Adele's 20-day-old play joins GB, Tarkan's second play TR.
    {
        const auto l = wm::aggregate(s.artistListening(StatsPeriod::Month, kNow), countryOf, atlas);
        const auto* tr = l.find("TR");
        const auto* gb = l.find("GB");
        CHECK(tr && tr->listenedMs == 480'000);
        CHECK(gb && gb->listenedMs == 540'000);
        CHECK(!l.countries.empty() && l.countries[0].code == "GB");
        CHECK(gb && gb->artists.size() == 2 && gb->artists[0].artist.name == "Adele");
    }
    // All time.
    {
        const auto l = wm::aggregate(s.artistListening(StatsPeriod::All, kNow), countryOf, atlas);
        const auto* gb = l.find("GB");
        CHECK(gb && gb->listenedMs == 840'000 && gb->streams == 3);
        CHECK(l.totalMs == 180'000 + 200'000 + 100'000 + 240'000 + 300'000 + 300'000 + 60'000 + 50'000 + 20'000);
    }
    // One local year (UTC+3 all year): 200 days ago is 2026-05-13, so 2026 holds everything; 2025 nothing.
    {
        const LocalClock plus3 = [](int64_t t) { return t + 3 * 3600; };
        const auto year = s.artistListening(2026, plus3);
        int64_t sum = 0;
        for (const auto& a : year) sum += a.listenedMs;
        CHECK(sum == 1'450'000);
        CHECK(s.artistListening(2025, plus3).empty());
    }
    // The play in progress counts provisionally.
    {
        s.trackStarted(track("t8", "Kuzu Kuzu", {tarkan}), 0, kNow - 100, 1'000);
        s.progress(60'000, true, 200'000, 61'000, kNow - 40);
        const auto l = wm::aggregate(s.artistListening(StatsPeriod::Week, kNow), countryOf, atlas);
        const auto* tr = l.find("TR");
        CHECK(tr && tr->listenedMs == 340'000);
        s.stop(62'000);
    }
    // Nothing known yet: everything waits, nothing is placed.
    {
        const auto l = wm::aggregate(s.artistListening(StatsPeriod::All, kNow), [](const catalog::ArtistRef&) { return std::string(); }, atlas);
        CHECK(l.countries.empty() && l.placedArtists == 0 && l.unknownArtists == 0 && l.artists == 7);
    }
}

// ---- the store ------------------------------------------------------------------------------------------------------

static void testCache() {
    std::printf("cache\n");
    constexpr int64_t kNow = 1'796'000'000;
    wm::CountryStore st;
    const catalog::ArtistRef byId{"spotify:artist:1", "Duman"}, byName{"", "duman"}, other{"ytm:artist:UC2", "Duman"};
    CHECK(!st.find(byId));
    st.set(byId, {"TR", "b2f6e6d9-0000-0000-0000-000000000000", kNow});
    CHECK(st.countryOf(byId) == "TR");
    CHECK(st.countryOf(byName) == "TR");   // the id's answer fills the empty name
    CHECK(st.countryOf(other) == "TR");    // another catalog's credit of that name: by its name
    // A namesake's answer by id does not overwrite a name that has an answer.
    st.set({"spotify:artist:2", "Duman"}, {"FR", "", kNow});
    CHECK(st.countryOf({"spotify:artist:2", "Duman"}) == "FR");
    CHECK(st.countryOf(byName) == "TR");
    // A name answer serves the name; an unknown one is kept too.
    st.set({"", "Nobody Knows"}, {"", "", kNow});
    CHECK(st.find({"", "NOBODY KNOWS"}) != nullptr);
    CHECK(st.countryOf({"", "Nobody Knows"}).empty());
    // Freshness: a found country for a year, an unknown one for two months; an answer from the future is due.
    CHECK(st.fresh(byId, kNow + 300 * 86'400));
    CHECK(!st.fresh(byId, kNow + 366 * 86'400));
    CHECK(st.fresh({"", "Nobody Knows"}, kNow + 59 * 86'400));
    CHECK(!st.fresh({"", "Nobody Knows"}, kNow + 61 * 86'400));
    CHECK(!st.fresh(byId, kNow - 10));
    CHECK(!st.fresh({"", "Never Asked"}, kNow));
    const uint64_t rev = st.revision();
    st.set(byId, {"TR", "b2f6e6d9-0000-0000-0000-000000000000", kNow + 1});
    CHECK(st.revision() == rev);   // the same answer again: no change to show

    // JSON round trip.
    const json j = st.toJson();
    wm::CountryStore back;
    back.fromJson(j);
    CHECK(back.size() == st.size());
    CHECK(back.countryOf(byId) == "TR");
    CHECK(back.find(byId) && back.find(byId)->mbid == "b2f6e6d9-0000-0000-0000-000000000000");
    CHECK(back.find({"", "Nobody Knows"}) && back.find({"", "Nobody Knows"})->at == kNow);
    // Damaged entries are skipped; codes are normalized.
    back.fromJson(json::parse(R"({"version":1,"artists":{"a":{"c":"tr","t":5},"b":"x","c":{"c":"GB"},"":{"c":"FR","t":1},
                                   "d":{"c":"XG","t":7,"m":3}}})"));
    CHECK(back.size() == 2);
    CHECK(back.countryOf({"a", ""}) == "TR");
    CHECK(back.countryOf({"d", ""}) == "DE");
    back.fromJson(json::parse("[1,2]"));
    CHECK(back.size() == 0);

    // File round trip (SafeFile: a .tmp swapped in, the previous file kept as .old).
    const fs::path file = g_dir / "store" / "artist-countries.json";
    CHECK(st.save(file));
    CHECK(fs::exists(file));
    wm::CountryStore loaded;
    CHECK(loaded.load(file));
    CHECK(loaded.size() == st.size());
    CHECK(loaded.countryOf(byName) == "TR");
    st.set({"", "Barış Manço"}, {"TR", "", kNow});
    CHECK(st.save(file));
    CHECK(loaded.load(file) && loaded.countryOf({"", "barış manço"}) == "TR");
    wm::CountryStore missing;
    CHECK(!missing.load(g_dir / "store" / "none.json"));
    CHECK(missing.size() == 0);
}

// ---- charts -----------------------------------------------------------------------------------------------------------

static void testCharts() {
    std::printf("charts\n");
    const auto tr = ytm::parseCharts(fixture("charts_tr.json"));
    CHECK(!tr.global);
    CHECK(tr.artists.size() == 6);
    CHECK(!tr.artists.empty() && tr.artists[0].title == "BLOK3" && tr.artists[0].id == "ytm:artist:UCZpmeLoLLb3vmxgscRyLPgw");
    for (const auto& a : tr.artists) CHECK(a.id.rfind("ytm:artist:", 0) == 0 && !a.title.empty());
    CHECK(tr.playlists.size() == 3);
    CHECK(!tr.playlists.empty() && tr.playlists[0].id.rfind("ytm:playlist:", 0) == 0);
    bool top100 = false;
    for (const auto& p : tr.playlists) top100 = top100 || p.title == "Top 100 Music Videos Turkey";
    CHECK(top100);
    const auto global = ytm::parseCharts(fixture("charts_global.json"));
    CHECK(global.global);
    CHECK(!global.artists.empty());
    CHECK(!ytm::parseCharts(json::object()).global);
    CHECK(ytm::parseCharts(json::object()).artists.empty());
    // The picker's form keys name the country (real keys), whatever the UI language says on the button.
    CHECK(ytm::chartMenuCountry("EidleHBsb3JlX2NoYXJ0c19jb3VudHJ5X21lbnVfMzE2NzY2NTY3VFIgkQEoAQ%3D%3D") == "TR");
    CHECK(ytm::chartMenuCountry("EidleHBsb3JlX2NoYXJ0c19jb3VudHJ5X21lbnVfMzE2NzY2NTY3WlogkQEoAQ%3D%3D") == "ZZ");
    CHECK(ytm::chartMenuCountry("").empty());
    CHECK(ytm::chartMenuCountry("bm90IGEga2V5").empty());   // "not a key"
    auto relabel = [](json j, const std::string& label) {
        // Every title of the picker in another language: the detection does not read them.
        std::function<void(json&)> walk = [&](json& n) {
            if (n.is_object()) {
                if (auto it = n.find("musicSortFilterButtonRenderer"); it != n.end()) {
                    (*it)["title"] = json{{"runs", json::array({json{{"text", label}}})}};
                    for (auto& o : (*it)["menu"]["musicMultiSelectMenuRenderer"]["options"])
                        o["musicMultiSelectMenuItemRenderer"]["title"] = json{{"runs", json::array({json{{"text", label}}})}};
                }
                for (auto& [k, v] : n.items()) walk(v);
            } else if (n.is_array()) {
                for (auto& v : n) walk(v);
            }
        };
        walk(j);
        return j;
    };
    CHECK(!ytm::parseCharts(relabel(fixture("charts_tr.json"), "Global")).global);
    CHECK(ytm::parseCharts(relabel(fixture("charts_global.json"), "Küresel")).global);

    // Where YouTube Music has no chart (Mongolia, a real answer): MusicBrainz' artists of the country by tag votes.
    const json mn = fixture("country_mn.json");
    const auto ranked = mb::detail::rankCountryArtists(mn, "MN", 5);
    std::vector<std::string> names;
    for (const auto& a : ranked) names.push_back(a.name);
    CHECK((names == std::vector<std::string>{"The HU", "Хурд", "Growl of Clown", "Uuhai", "Nisvanis"}));
    CHECK(!ranked.empty() && ranked[0].id == "8601a656-4830-457c-a3f1-f25b105d1629");
    CHECK(mb::detail::rankCountryArtists(mn, "TR", 5).empty());          // hits of another country never count
    CHECK(mb::detail::rankCountryArtists(mn, "MN", 100).size() == 11);   // only artists with votes
}

int main() {
    testenv::utf8Console();
    g_dir = testenv::tempDir() / ("st-worldmap-test-" + std::to_string(testenv::pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    testenv::setEnv("SHADETUBE_DATA_DIR", g_dir / "profile");

    testArea();
    testAsset();
    testProjection();
    testAggregation();
    testCache();
    testCharts();

    fs::remove_all(g_dir, ec);
    if (g_failures) {
        std::printf("worldmap_test: %d FAILED\n", g_failures);
        return 1;
    }
    std::printf("worldmap_test: all passed\n");
    return 0;
}
