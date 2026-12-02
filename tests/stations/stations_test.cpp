// stations_test: checks for the radio builder (app/StationMix, musicbrainz/LbRadio).
//
//   lbradio : the troi prompt (artists, tags, reserved characters), the knob -> mode -> popularity mapping, LB Radio
//             answers from saved fixtures (tests/stations/fixtures): a JSPF playlist (payload-wrapped, string / list
//             identifiers, a track without one, a duplicate), the 401 answer explore gives without a token, the tag
//             radio, the artist radio (distinct recordings, artists taking turns), recording metadata (names, artists,
//             year, ISRCs, release group, cover) and the recording -> track mapping
//   mix     : the familiar share for the knob, the era (years in range, unknown years vouched for by the era's
//             artists), the blocklist, the queue exclusions, a song in both pools kept once (as familiar), the artist
//             cap and spacing, the other pool filling in, seeded determinism
//   store   : stations.json round trip and its tolerance (missing ids / seeds, duplicates, too many seeds or stations,
//             the knob and years clamped, a reversed era), names, summaries, definition keys, MBIDs, labels
//   live    : (`stations_test live`) a handful of real LB Radio calls: an artist's radio, a tag radio, recording
//             metadata and explore without a token (401). Uses a temporary profile next to the exe.
#include "app/StationMix.h"
#include "core/Utf.h"
#include "musicbrainz/LbRadio.h"
#include "musicbrainz/MusicBrainz.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace st;
using namespace st::app::stations;
namespace lb = st::mb::lbradio;
namespace fs = std::filesystem;
using catalog::Track;
using json = nlohmann::json;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static json fixture(const char* name) {
    std::ifstream f(fs::path(ST_STATIONS_FIXTURES) / name, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return json::parse(ss.str(), nullptr, false);
}

static Track track(const std::string& id, const std::string& title, const std::string& artist) {
    Track t;
    t.id = id;
    t.name = title;
    t.artists = {{"", artist}};
    t.durationMs = 200000;
    return t;
}

// ---- lbradio ----------------------------------------------------------------------------------------------------------

static void testPrompt() {
    std::printf("== prompt\n");
    using K = lb::PromptTerm::Kind;
    CHECK(lb::prompt({{K::Artist, "Daft Punk"}, {K::Artist, "Justice"}, {K::Tag, "house"}, {K::Tag, "french touch"}}) ==
          "artist:(Daft Punk) artist:(Justice) tag:(house,french touch)::or");
    CHECK(lb::prompt({{K::Tag, "trip hop"}}) == "tag:(trip hop)::or");
    CHECK(lb::prompt({{K::Artist, "Massive Attack"}}) == "artist:(Massive Attack)");
    // troi's reserved characters are dropped, blanks trimmed, empty terms skipped.
    CHECK(lb::prompt({{K::Artist, " AC/DC (live): best, of "}}) == "artist:(AC/DC live best of)");
    CHECK(lb::prompt({{K::Artist, "():,"}, {K::Tag, " "}}).empty());
    CHECK(lb::prompt({}).empty());

    std::printf("== modes\n");
    CHECK(lb::modeFor(0) == lb::Mode::Easy);
    CHECK(lb::modeFor(0.33) == lb::Mode::Easy);
    CHECK(lb::modeFor(0.5) == lb::Mode::Medium);
    CHECK(lb::modeFor(0.66) == lb::Mode::Medium);
    CHECK(lb::modeFor(0.67) == lb::Mode::Hard);
    CHECK(lb::modeFor(1) == lb::Mode::Hard);
    CHECK(std::string(lb::modeName(lb::Mode::Easy)) == "easy");
    CHECK(std::string(lb::modeName(lb::Mode::Medium)) == "medium");
    CHECK(std::string(lb::modeName(lb::Mode::Hard)) == "hard");
    const auto easy = lb::popularity(lb::Mode::Easy), hard = lb::popularity(lb::Mode::Hard);
    CHECK(easy.begin > hard.begin && easy.end >= hard.end);
    CHECK(easy.begin >= 0 && easy.end <= 100 && hard.begin >= 0 && hard.end <= 100);
}

static void testParsing() {
    std::printf("== jspf\n");
    const json explore = fixture("lb_explore.json");
    CHECK(explore.is_object());
    auto recs = lb::parseJspf(explore);
    CHECK(recs.size() == 4);   // five tracks with an identifier, one of them twice; one without
    if (recs.size() == 4) {
        CHECK(recs[0].mbid == "f99c04dc-9f75-4af8-bdf8-465c40c18822");   // a plain-string identifier
        CHECK(recs[0].title == "Imagine");
        CHECK(recs[0].artists.size() == 1 && recs[0].artists[0].name == "A Perfect Circle");
        CHECK(recs[0].artists[0].id == "078a9376-3c04-4280-b7d7-b20e158f345d");
        CHECK(recs[0].durationMs == 296000);
        CHECK(recs[0].releaseName == "eMOTIVe");
        CHECK(!recs[0].images.empty());
        CHECK(recs[1].mbid == "1915a499-6e16-4fe3-93db-01dca52ce0e6");   // a list identifier
        for (const auto& r : recs) CHECK(r.named() && r.mbid.size() == 36);
        std::set<std::string> ids;
        for (const auto& r : recs) ids.insert(r.mbid);
        CHECK(ids.size() == recs.size());
    }
    // The same playlist as {"playlist": …} and bare.
    const json& playlist = explore["payload"]["jspf"]["playlist"];
    CHECK(lb::parseJspf(json{{"playlist", playlist}}).size() == 4);
    CHECK(lb::parseJspf(playlist).size() == 4);
    // Explore without a token: the 401 body has no playlist.
    const json denied = fixture("lb_explore_401.json");
    CHECK(denied.is_object() && denied.value("code", 0) == 401);
    CHECK(lb::parseJspf(denied).empty());
    CHECK(lb::parseJspf(json()).empty());
    CHECK(lb::parseJspf(json::array()).empty());

    std::printf("== tag radio\n");
    auto tags = lb::parseTagRecordings(fixture("lb_tags.json"));
    CHECK(tags.size() == 10);   // twelve rows: a duplicate and one without an MBID
    for (const auto& r : tags) CHECK(r.mbid.size() == 36 && r.title.empty() && !r.named());
    CHECK(lb::parseTagRecordings(json::object()).empty());

    std::printf("== artist radio\n");
    auto artist = lb::parseArtistRadio(fixture("lb_artist_radio.json"));
    CHECK(artist.size() == 9);   // three artists, three recordings each; the duplicate once
    if (artist.size() == 9) {
        // Taking turns: every run of three has three different artists.
        for (size_t i = 0; i + 3 <= artist.size(); i += 3) {
            std::set<std::string> names;
            for (size_t k = i; k < i + 3; ++k) names.insert(artist[k].artists.empty() ? "" : artist[k].artists[0].name);
            CHECK(names.size() == 3);
        }
        CHECK(artist[0].mbid == "a1a24e26-241f-4e17-b851-a6356d39d5d3");
        CHECK(artist[0].artists[0].name == "Morcheeba" && artist[0].artists[0].id == "067102ea-9519-4622-9077-57ca4164cfbb");
        CHECK(artist[0].listens == 282);
        CHECK(artist[0].title.empty());
    }
    CHECK(lb::parseArtistRadio(json::array()).empty());

    std::printf("== metadata\n");
    std::vector<lb::Recording> all = artist;
    all.insert(all.end(), tags.begin(), tags.end());
    lb::applyMetadata(all, fixture("lb_metadata.json"));
    int named = 0;
    for (const auto& r : all) named += r.named() ? 1 : 0;
    CHECK(named == 3);   // the fixture knows three of them; the others stay as they were
    auto byId = [&](const std::string& id) -> const lb::Recording* {
        for (const auto& r : all)
            if (r.mbid == id) return &r;
        return nullptr;
    };
    if (const auto* r = byId("02c6479d-1d6b-48fc-9127-8f750ba39a20")) {
        CHECK(r->title == "Born Yesterday");
        CHECK(r->artists.size() == 1 && r->artists[0].name == "Rob Dougan");
        CHECK(r->artists[0].id == "42edf21b-2dda-4382-aa6b-49b6483bcf73");
        CHECK(r->year == 2001);
        CHECK(r->durationMs == 319960);
        CHECK(r->isrcs.size() == 1 && r->isrcs[0] == "GBBXH0100131");
        CHECK(r->releaseGroupMbid == "8652e0ab-2f79-39b9-a3ba-cb4a44b75941");
        CHECK(r->releaseName == "Furious Angels");
        CHECK(!r->images.empty());
        const Track t = lb::toTrack(*r);
        CHECK(t.id == r->mbid && t.name == "Born Yesterday" && t.album.id == r->releaseGroupMbid);
        CHECK(t.artists.size() == 1 && t.durationMs == 319960 && !t.album.images.empty());
    } else {
        CHECK(!"Born Yesterday missing");
    }
    if (const auto* r = byId("a1a24e26-241f-4e17-b851-a6356d39d5d3")) {
        CHECK(r->title == "Even Though (acoustic)" && r->year == 2011);
        CHECK(r->listens == 282);   // kept from the artist radio
    }
    if (const auto* r = byId("de25c0df-b175-4dcd-be10-6a6dc5175b71")) CHECK(r->isrcs.size() == 2 && r->year == 1997);
    if (const auto* r = byId("90d7ef38-efc3-4815-9fa8-709cfb9fd82c")) {
        CHECK(!r->named());
        CHECK(r->artists.size() == 1 && r->artists[0].name == "Massive Attack");   // the radio's artist stays
    }
    // A damaged answer changes nothing.
    auto copy = all;
    lb::applyMetadata(copy, json::array());
    lb::applyMetadata(copy, json{{"02c6479d-1d6b-48fc-9127-8f750ba39a20", 5}});
    CHECK(copy.size() == all.size() && copy[0].title == all[0].title);
}

// ---- mix ----------------------------------------------------------------------------------------------------------------

struct Pools {
    std::vector<Candidate> familiar, discovery;
};

// Familiar: 10 songs by 5 artists (F0..F4), no years. Discovery: 40 songs by 20 artists (D0..D19), years 1970..2009.
static Pools pools() {
    Pools p;
    for (int i = 0; i < 10; ++i)
        p.familiar.push_back({track("fam" + std::to_string(i), "Familiar " + std::to_string(i), "F" + std::to_string(i % 5)), 0});
    for (int i = 0; i < 40; ++i)
        p.discovery.push_back({track("disc" + std::to_string(i), "Discovery " + std::to_string(i), "D" + std::to_string(i % 20)),
                               1970 + i});
    return p;
}

static std::map<std::string, int> artistCounts(const MixResult& r) {
    std::map<std::string, int> m;
    for (const auto& t : r.tracks) ++m[t.artists.empty() ? "" : t.artists[0].name];
    return m;
}

static void checkShape(const MixResult& r) {
    CHECK(r.tracks.size() == r.fromDiscovery.size());
    CHECK(static_cast<int>(r.tracks.size()) == r.familiarCount + r.discoveryCount);
    int disc = 0;
    for (bool b : r.fromDiscovery) disc += b ? 1 : 0;
    CHECK(disc == r.discoveryCount);
    std::set<std::string> ids;
    for (const auto& t : r.tracks) CHECK(ids.insert(t.id).second);   // every song once
    for (const auto& [artist, n] : artistCounts(r)) CHECK(n <= kMaxPerArtist);
}

static void testMix() {
    std::printf("== mix\n");
    CHECK(familiarShare(0) == 0.75);
    CHECK(familiarShare(1) == 0);
    CHECK(familiarShare(0.5) == 0.375);
    CHECK(familiarShare(-1) == 0.75 && familiarShare(2) == 0);

    const Pools p = pools();
    MixInput in;
    in.familiar = p.familiar;
    in.discovery = p.discovery;
    in.count = 24;
    in.seed = 42;

    // The knob in the middle: 0.375 of 24 = 9 familiar songs, spread through the batch.
    in.knob = 0.5;
    MixResult r = mix(in);
    checkShape(r);
    CHECK(r.tracks.size() == 24);
    CHECK(r.familiarCount == 9 && r.discoveryCount == 15);
    {
        int firstHalf = 0;
        for (size_t i = 0; i < 12; ++i) firstHalf += r.fromDiscovery[i] ? 0 : 1;
        CHECK(firstHalf >= 3 && firstHalf <= 6);   // not bunched at either end
    }
    for (size_t i = 0; i < r.tracks.size(); ++i)
        CHECK(r.fromDiscovery[i] == (r.tracks[i].id.rfind("disc", 0) == 0));
    // No artist twice in a row (there are plenty of others).
    for (size_t i = 1; i < r.tracks.size(); ++i) CHECK(r.tracks[i].artists[0].name != r.tracks[i - 1].artists[0].name);

    // Full discovery: no familiar songs; full familiar: as many as the pool has (10 < 18), discovery fills in.
    in.knob = 1;
    r = mix(in);
    checkShape(r);
    CHECK(r.familiarCount == 0 && r.discoveryCount == 24);
    in.knob = 0;
    r = mix(in);
    checkShape(r);
    CHECK(r.familiarCount == 10 && r.discoveryCount == 14);
    in.knob = 0.5;

    // Determinism: the same seed gives the same batch, another seed another order (same share).
    const MixResult a = mix(in), b = mix(in);
    CHECK(a.tracks.size() == b.tracks.size());
    bool same = a.tracks.size() == b.tracks.size();
    for (size_t i = 0; same && i < a.tracks.size(); ++i) same = a.tracks[i].id == b.tracks[i].id;
    CHECK(same);
    MixInput other = in;
    other.seed = 4242;
    const MixResult c = mix(other);
    CHECK(c.familiarCount == a.familiarCount);
    bool differs = false;
    for (size_t i = 0; i < std::min(a.tracks.size(), c.tracks.size()); ++i) differs = differs || a.tracks[i].id != c.tracks[i].id;
    CHECK(differs);
    // The light shuffle keeps the pools' ranks roughly: the best discovery songs come early.
    {
        int early = 0;
        for (size_t i = 0; i < 8; ++i)
            if (a.fromDiscovery[i] && std::stoi(a.tracks[i].id.substr(4)) < 20) ++early;
        CHECK(early >= 3);
    }

    std::printf("== mix: blocklist, exclusions, duplicates\n");
    {
        MixInput m = in;
        m.blocked = [](const Track& t) { return t.id == "disc0" || t.artists[0].name == "F1"; };
        m.excluded = [](const Track& t) { return t.id == "disc1" || t.id == "fam0"; };
        const MixResult x = mix(m);
        checkShape(x);
        for (const auto& t : x.tracks) {
            CHECK(t.id != "disc0" && t.id != "disc1" && t.id != "fam0");
            CHECK(t.artists[0].name != "F1");
        }
        CHECK(x.tracks.size() == 24);
    }
    {
        // A discovery song that is a familiar one (same folded title + artist): kept once, as familiar.
        MixInput m = in;
        m.knob = 0;
        m.discovery.insert(m.discovery.begin(), {track("mbid-of-fam3", "Familiar 3 (2011 Remaster)", "F3"), 1995});
        const MixResult x = mix(m);
        checkShape(x);
        int copies = 0;
        for (const auto& t : x.tracks) copies += t.artists[0].name == "F3" && t.name.rfind("Familiar 3", 0) == 0 ? 1 : 0;
        CHECK(copies == 1);
        for (const auto& t : x.tracks) CHECK(t.id != "mbid-of-fam3");
        // Unplayable / untitled candidates never come.
        MixInput u = in;
        u.discovery[0].track.playable = false;
        u.discovery[1].track.name.clear();
        const MixResult y = mix(u);
        for (const auto& t : y.tracks) CHECK(t.id != "disc0" && t.id != "disc1");
    }

    std::printf("== mix: artist cap\n");
    {
        MixInput m;
        for (int i = 0; i < 12; ++i) m.discovery.push_back({track("one" + std::to_string(i), "One " + std::to_string(i), "Solo"), 0});
        m.knob = 1;
        m.count = 10;
        m.seed = 7;
        const MixResult x = mix(m);
        checkShape(x);
        CHECK(static_cast<int>(x.tracks.size()) == kMaxPerArtist);   // one artist: the cap ends the batch
        // Two artists: alternating, three each.
        for (int i = 0; i < 12; ++i) m.discovery.push_back({track("two" + std::to_string(i), "Two " + std::to_string(i), "Duo"), 0});
        const MixResult y = mix(m);
        checkShape(y);
        CHECK(y.tracks.size() == 6);
        for (size_t i = 1; i < y.tracks.size(); ++i) CHECK(y.tracks[i].artists[0].name != y.tracks[i - 1].artists[0].name);
    }

    std::printf("== mix: era\n");
    {
        MixInput m = in;
        m.eraFrom = 1990;
        m.eraTo = 1999;
        m.knob = 1;
        MixResult x = mix(m);
        checkShape(x);
        CHECK(x.tracks.size() == 10);   // disc20..disc29 only (D0..D9: one each, under the cap)
        for (const auto& t : x.tracks) {
            const int n = std::stoi(t.id.substr(4));
            CHECK(n >= 20 && n <= 29);
        }
        // Familiar songs have no year: only those by an artist with a discovery song in the era stay.
        MixInput f = m;
        f.knob = 0;
        f.familiar.push_back({track("famD5", "Own song by D5", "D5"), 0});      // D5 has 1995 (disc25): in
        f.familiar.push_back({track("famOld", "Own old song", "D5"), 1975});    // a known year outside: out
        f.familiar.push_back({track("famNew", "Own new song", "F0"), 1995});    // a known year inside: in
        x = mix(f);
        checkShape(x);
        std::set<std::string> ids;
        for (const auto& t : x.tracks) ids.insert(t.id);
        CHECK(ids.contains("famD5") && ids.contains("famNew") && !ids.contains("famOld"));
        for (const auto& t : x.tracks) CHECK(t.id.rfind("fam", 0) != 0 || t.id == "famD5" || t.id == "famNew");
        // An open end: from 2000 on.
        MixInput o = in;
        o.eraFrom = 2000;
        o.knob = 1;
        x = mix(o);
        for (const auto& t : x.tracks) CHECK(std::stoi(t.id.substr(4)) >= 30);
        // A discovery song without a year is dropped while an era is set.
        MixInput u = m;
        u.discovery.insert(u.discovery.begin(), {track("noyear", "No year", "D25"), 0});
        x = mix(u);
        for (const auto& t : x.tracks) CHECK(t.id != "noyear");
    }

    // Nothing to mix: an empty batch.
    MixInput none;
    CHECK(mix(none).tracks.empty());
    MixInput zero = in;
    zero.count = 0;
    CHECK(mix(zero).tracks.empty());
}

// ---- store --------------------------------------------------------------------------------------------------------------

static Station sample() {
    Station s;
    s.id = "st1";
    s.name = L"Akşam";
    s.discovery = 0.6f;
    s.eraFrom = 1990;
    s.eraTo = 2009;
    s.createdAt = 1700000000;
    s.playedAt = 1700001000;
    s.seeds.push_back({SeedKind::Artist, "spotify:artist:abc", "Massive Attack", "", "10adbe5e-a2c0-4bf3-8249-2b4cbf6e6ca8",
                       "https://img/ma.jpg"});
    s.seeds.push_back({SeedKind::Track, "ytm:track:xyz", "Teardrop", "Massive Attack", "", "https://img/td.jpg"});
    s.seeds.push_back({SeedKind::Tag, "", "trip hop"});
    s.seeds.push_back({SeedKind::Mood, "", "chill"});
    return s;
}

static void testStore() {
    std::printf("== store\n");
    const Station s = sample();
    const json j = toJson({s});
    CHECK(j.value("version", 0) == 1);
    const auto back = fromJson(j);
    CHECK(back.size() == 1);
    if (back.size() == 1) {
        const Station& b = back[0];
        CHECK(b.id == s.id && b.name == s.name && b.eraFrom == 1990 && b.eraTo == 2009);
        CHECK(std::abs(b.discovery - 0.6f) < 0.001f);
        CHECK(b.createdAt == s.createdAt && b.playedAt == s.playedAt);
        CHECK(b.seeds == s.seeds);
    }
    // Survives a dump / parse (what stations.json holds).
    CHECK(fromJson(json::parse(j.dump())).size() == 1);

    // Tolerance.
    json bad = json::parse(R"({"version": 1, "stations": [
        {"id": "a", "seeds": [{"kind": "artist", "name": "A"}], "discovery": 7, "eraFrom": 2010, "eraTo": 1990},
        {"id": "a", "seeds": [{"kind": "artist", "name": "Dup"}]},
        {"seeds": [{"kind": "artist", "name": "No id"}]},
        {"id": "b", "seeds": []},
        {"id": "c", "seeds": [{"kind": "tag"}]},
        {"id": "d", "seeds": [{"kind": "weird", "name": "X"}, {"kind": "tag", "name": "t1"}, {"kind": "tag", "name": "t2"},
                               {"kind": "tag", "name": "t3"}, {"kind": "tag", "name": "t4"}, {"kind": "tag", "name": "t5"}],
         "discovery": -3, "eraFrom": 1500, "eraTo": "x"},
        5, null
    ]})");
    const auto t = fromJson(bad);
    CHECK(t.size() == 2);
    if (t.size() == 2) {
        CHECK(t[0].id == "a" && t[0].seeds.size() == 1 && t[0].seeds[0].name == "A");
        CHECK(t[0].discovery == 1.f);
        CHECK(t[0].eraFrom == 1990 && t[0].eraTo == 2010);   // swapped
        CHECK(t[1].id == "d" && static_cast<int>(t[1].seeds.size()) == kMaxSeeds);
        CHECK(t[1].seeds[0].kind == SeedKind::Artist);   // an unknown kind reads as an artist
        CHECK(t[1].discovery == 0.f);
        CHECK(t[1].eraFrom == kMinYear && t[1].eraTo == 0);
    }
    CHECK(fromJson(json()).empty());
    CHECK(fromJson(json::array()).empty());
    CHECK(fromJson(json{{"stations", 3}}).empty());
    // At most kMaxStations.
    std::vector<Station> many;
    for (int i = 0; i < kMaxStations + 7; ++i) {
        Station x = sample();
        x.id = "s" + std::to_string(i);
        many.push_back(x);
    }
    CHECK(static_cast<int>(fromJson(toJson(many)).size()) == kMaxStations);

    std::printf("== names\n");
    Station n = sample();
    n.name.clear();
    CHECK(defaultName(n) == L"Massive Attack, Teardrop, Trip hop +1");
    CHECK(displayName(n) == defaultName(n));
    CHECK(displayName(s) == L"Akşam");
    n.seeds.resize(2);
    CHECK(defaultName(n) == L"Massive Attack, Teardrop");
    n.seeds = {{SeedKind::Mood, "", "chill"}};
    CHECK(defaultName(n) == L"Sakin");   // the mood's name (Turkish: no catalog loaded)
    n.seeds = {{SeedKind::Mood, "", "unknown-mood"}};
    CHECK(defaultName(n) == L"unknown-mood");
    n.seeds.clear();
    CHECK(defaultName(n) == L"Yeni istasyon");
    CHECK(seedLabel({SeedKind::Tag, "", "house"}) == L"House");
    setTagLabeler([](std::string_view tag) { return std::wstring(L"<") + toWide(std::string(tag)) + L">"; });
    CHECK(seedLabel({SeedKind::Tag, "", "house"}) == L"<house>");
    setTagLabeler(nullptr);
    CHECK(seedLabel({SeedKind::Artist, "", "house"}) == L"house");

    CHECK(summary(s) == L"%60 keşif · 1990–2009");
    Station e = s;
    e.eraFrom = 0;
    e.eraTo = 0;
    CHECK(summary(e) == L"%60 keşif");
    CHECK(eraText(e).empty());
    e.eraFrom = 1990;
    CHECK(eraText(e) == L"1990+");
    e.eraFrom = 0;
    e.eraTo = 1979;
    CHECK(eraText(e) == L"–1979");

    std::printf("== keys\n");
    Station k = sample();
    const std::string k0 = definitionKey(k);
    k.name = L"Başka ad";
    k.playedAt = 5;
    k.seeds[0].mbid.clear();   // found later: the same station
    k.seeds[0].image.clear();
    CHECK(definitionKey(k) == k0);
    k.discovery = 0.7f;
    CHECK(definitionKey(k) != k0);
    k = sample();
    k.eraTo = 2019;
    CHECK(definitionKey(k) != k0);
    k = sample();
    k.seeds.pop_back();
    CHECK(definitionKey(k) != k0);

    CHECK(isMbid("10adbe5e-a2c0-4bf3-8249-2b4cbf6e6ca8"));
    CHECK(!isMbid("10ADBE5E-A2C0-4BF3-8249-2B4CBF6E6CA8"));
    CHECK(!isMbid("spotify:artist:abc"));
    CHECK(!isMbid("10adbe5e-a2c0-4bf3-8249-2b4cbf6e6ca"));
    CHECK(!isMbid("10adbe5e+a2c0-4bf3-8249-2b4cbf6e6ca8"));
    CHECK(std::string(seedKindName(SeedKind::Mood)) == "mood");
    CHECK(moods().size() >= 6 && genres().size() >= 10);
}

// ---- live -----------------------------------------------------------------------------------------------------------------

static void testLive() {
    std::printf("== live\n");
    const YoutubeExplode::CancellationToken ct;
    const std::string massiveAttack = "10adbe5e-a2c0-4bf3-8249-2b4cbf6e6ca8";
    auto artist = lb::artistRadio(massiveAttack, lb::Mode::Medium, 5, 3, true, ct);
    std::printf("   artist radio: %zu recordings\n", artist.size());
    CHECK(artist.size() >= 5);
    std::set<std::string> artists;
    for (const auto& r : artist) artists.insert(r.artists.empty() ? "" : r.artists[0].name);
    CHECK(artists.size() >= 2);   // similar artists too
    auto tags = lb::tagRadio({"trip hop", "downtempo"}, lb::Mode::Easy, false, 40, true, ct);
    std::printf("   tag radio: %zu recordings\n", tags.size());
    CHECK(tags.size() >= 10);
    CHECK(lb::tagRadio({"no-such-tag-shadetube-test"}, lb::Mode::Easy, false, 10, true, ct).empty());
    std::vector<lb::Recording> named(artist.begin(), artist.begin() + std::min<size_t>(artist.size(), 15));
    named.insert(named.end(), tags.begin(), tags.begin() + std::min<size_t>(tags.size(), 15));
    lb::recordingMetadata(named, true, ct);
    int ok = 0, years = 0;
    for (const auto& r : named) {
        ok += r.named() ? 1 : 0;
        years += r.year > 0 ? 1 : 0;
    }
    std::printf("   metadata: %d of %zu named, %d with a year\n", ok, named.size(), years);
    for (size_t i = 0; i < named.size() && i < 5; ++i)
        std::printf("     %s - %s (%d)\n", named[i].artists.empty() ? "?" : named[i].artists[0].name.c_str(),
                    named[i].title.c_str(), named[i].year);
    CHECK(ok >= static_cast<int>(named.size()) * 8 / 10);
    CHECK(years >= ok / 2);
    // explore without a token: ListenBrainz asks for one.
    int status = 0;
    try {
        const auto r = lb::explore("tag:(trip hop)::or", lb::Mode::Easy, "", ct);
        std::printf("   explore without a token: %zu recordings\n", r.size());
        status = r.empty() ? 401 : 200;
    } catch (const mb::ApiError& e) {
        status = e.status;
        std::printf("   explore without a token: %d %s\n", e.status, e.what());
    }
    CHECK(status == 401);
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    const bool live = argc > 1 && std::string(argv[1]) == "live";
    // A temporary profile next to the exe (the network cache of the live part).
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path dir = fs::path(exe).parent_path() / L"stations_test_data";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", dir.c_str());

    testPrompt();
    testParsing();
    testMix();
    testStore();
    if (live) {
        try {
            testLive();
        } catch (const std::exception& e) {
            std::printf("  FAIL live exception: %s\n", e.what());
            ++g_failures;
        }
    }
    fs::remove_all(dir, ec);
    std::printf("\n%s (%d failures)\n", g_failures ? "FAILED" : "OK", g_failures);
    return g_failures ? 1 : 0;
}
