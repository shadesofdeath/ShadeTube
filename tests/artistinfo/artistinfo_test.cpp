// artistinfo_test: concerts, upcoming releases and "Şarkı hakkında" (docs/DEVELOPMENT.md, "Concerts and upcoming
// releases" and "About the song").
//
//   genius  : the song search pick, a song's description and relationships, the whole lookup over a fake transport
//   mb      : a recording's sample / remix relationships, a work's covers, an artist's Spotify link, announced release
//             groups
//   events  : app/ArtistEvents: ISO times, countdowns, city folding and the cities setting, an entry from an artist page,
//             the cache's JSON, the nearby concerts and "Yakında" lists, an artist page's announced release
//   songinfo: app/SongInfo: the cache's JSON and expiry, the Genius -> MusicBrainz chain, MusicBrainz as facts
//
// Offline (fixtures in tests/artistinfo/fixtures). Everything runs in a temp folder (SHADETUBE_DATA_DIR points there).
//
//   artistinfo_test live : Genius and MusicBrainz for a handful of songs and artists (read-only), printed coverage
#include "app/ArtistEvents.h"
#include "app/NewReleases.h"
#include "app/SongInfo.h"
#include "core/Utf.h"
#include "lyrics/SongFacts.h"
#include "musicbrainz/MusicBrainz.h"
#include "musicbrainz/Parse.h"

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace st;
using catalog::Concert;
using lyrics::Relation;
namespace fs = std::filesystem;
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

static std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string fixtureText(const char* name) {
    std::string s = readFile(fs::path(ARTISTINFO_FIXTURE_DIR) / name);
    if (s.empty()) {
        std::printf("  FAIL cannot load fixture %s\n", name);
        ++g_failures;
    }
    return s;
}

static json fixture(const char* name) {
    auto j = json::parse(fixtureText(name), nullptr, false);
    if (j.is_discarded()) {
        std::printf("  FAIL fixture %s is not JSON\n", name);
        ++g_failures;
    }
    return j;
}

static const lyrics::RelationGroup* group(const lyrics::SongFacts& f, Relation r) {
    for (const auto& g : f.relations)
        if (g.relation == r) return &g;
    return nullptr;
}

// ---- genius -----------------------------------------------------------------------------------------------------------

static void testGenius() {
    std::printf("genius\n");
    const std::string search = fixtureText("genius_search.json");
    CHECK(lyrics::pickGeniusSong(search, "Stronger", {"Kanye West"}) == 525);
    CHECK(lyrics::pickGeniusSong(search, "Stronger", {"Ye", "Kanye West"}) == 525);   // any of the artists
    CHECK(lyrics::pickGeniusSong(search, "Stronger", {"Britney Spears"}) == 0);
    CHECK(lyrics::pickGeniusSong(search, "Heartless", {"Kanye West"}) == 0);
    CHECK(lyrics::pickGeniusSong("<html>", "Stronger", {"Kanye West"}) == 0);

    auto f = lyrics::parseGeniusSong(fixtureText("genius_song.json"));
    CHECK(f.has_value());
    if (!f) return;
    CHECK(f->source == lyrics::kSourceGenius);
    CHECK(f->title == "Stronger" && f->artist == "Kanye West");
    CHECK(f->url == "https://genius.com/Kanye-west-stronger-lyrics");
    CHECK(f->description.rfind("The biggest hit and second single", 0) == 0);
    CHECK(f->description.find("youtube.com") == std::string::npos);   // the bare link line dropped
    CHECK(f->description.find("\n\n") == std::string::npos);
    // In Relation order, translations out, at most 12 each.
    for (size_t i = 1; i < f->relations.size(); ++i)
        CHECK(static_cast<int>(f->relations[i - 1].relation) < static_cast<int>(f->relations[i].relation));
    for (const auto& g : f->relations) CHECK(!g.songs.empty() && g.songs.size() <= lyrics::kMaxPerRelation);
    const auto* samples = group(*f, Relation::Samples);
    CHECK(samples && samples->songs.size() == 2);
    if (samples && samples->songs.size() == 2) {
        CHECK(samples->songs[0].title == "Harder Better Faster Stronger" && samples->songs[0].mainArtist == "Daft Punk");
        CHECK(samples->songs[0].url.rfind("https://genius.com/", 0) == 0);
        CHECK(samples->songs[1].mainArtist == "Edwin Birdsong");
    }
    CHECK(group(*f, Relation::SampledIn) && group(*f, Relation::SampledIn)->songs.size() == 12);
    CHECK(group(*f, Relation::Interpolates) && group(*f, Relation::CoveredBy) && group(*f, Relation::RemixedBy));
    CHECK(group(*f, Relation::PerformedLiveAs) && group(*f, Relation::PerformedLiveAs)->songs.size() == 2);
    CHECK(!group(*f, Relation::CoverOf) && !group(*f, Relation::RemixOf));
    CHECK(!lyrics::parseGeniusSong("{}") && !lyrics::parseGeniusSong("<!DOCTYPE html>"));
    // Genius' "?" placeholder is no description.
    auto q = lyrics::parseGeniusSong(R"({"response":{"song":{"id":1,"title":"T","primary_artist_names":"A","description":{"plain":"?"},"song_relationships":[]}}})");
    CHECK(q && q->description.empty() && q->empty());

    // The whole lookup over a fake transport: search, pick, the song; failures are nullopt; not found is empty.
    std::vector<std::string> asked;
    auto ok = [&](const std::string& url, const YoutubeExplode::CancellationToken&) {
        asked.push_back(url);
        YoutubeExplode::Http::HttpResponse r;
        r.statusCode = 200;
        r.body = url.find("/api/search/song") != std::string::npos ? search
                 : url.find("/api/songs/525") != std::string::npos ? fixtureText("genius_song.json")
                                                                    : std::string("{}");
        return r;
    };
    auto facts = lyrics::geniusSongFacts("Stronger (Explicit)", {"Kanye West"}, {}, ok);
    CHECK(facts && !facts->empty() && facts->title == "Stronger");
    CHECK(asked.size() == 2 && asked[0].find("per_page=10") != std::string::npos && asked[1].find("text_format=plain") != std::string::npos);
    CHECK(!asked.empty() && asked[0].find("Explicit") == std::string::npos);   // the version part is left out of the query
    asked.clear();
    auto none = lyrics::geniusSongFacts("Heartless", {"Kanye West"}, {}, ok);
    CHECK(none && none->empty() && none->source == lyrics::kSourceGenius && asked.size() == 1);
    auto blocked = lyrics::geniusSongFacts("Stronger", {"Kanye West"}, {}, [](const std::string&, const YoutubeExplode::CancellationToken&) {
        YoutubeExplode::Http::HttpResponse r;
        r.statusCode = 200;
        r.body = "<!DOCTYPE html><title>Just a moment...</title>";
        return r;
    });
    CHECK(!blocked);
    auto offline = lyrics::geniusSongFacts("Stronger", {"Kanye West"}, {}, [](const std::string&, const YoutubeExplode::CancellationToken&) -> YoutubeExplode::Http::HttpResponse {
        throw YoutubeExplode::Exceptions::HttpRequestException("offline");
    });
    CHECK(!offline);
}

// ---- musicbrainz ------------------------------------------------------------------------------------------------------

static void testMusicBrainz() {
    std::printf("mb\n");
    using namespace mb::detail;
    // "Stronger": samples HBFS; its work; mash-ups / the music video ignored.
    auto r = parseRecordingRelations(fixture("mb_recording_stronger.json"));
    CHECK(r.artist == "Kanye West");
    CHECK(r.samples.size() == 1 && r.sampledIn.empty() && r.remixOf.empty() && r.remixedBy.empty());
    if (!r.samples.empty()) CHECK(r.samples[0].title == "Harder, Better, Faster, Stronger" && r.samples[0].mainArtist == "Daft Punk");
    CHECK(r.workIds == std::vector<std::string>{"972c1bcc-b1dd-38e2-b881-37825c07d9ef"} && !r.cover);
    // HBFS: sampled in, remixed by (backward); edits / DJ mixes / mash-ups ignored.
    r = parseRecordingRelations(fixture("mb_recording_hbfs.json"));
    CHECK(r.sampledIn.size() == 5 && r.remixedBy.size() == 9 && r.samples.empty() && r.remixOf.empty());
    if (!r.remixedBy.empty()) CHECK(!r.remixedBy[0].id.empty() && !r.remixedBy[0].artist.empty());
    // A cover's work relationship.
    r = parseRecordingRelations(json::parse(R"({"artist-credit":[{"name":"X","artist":{"id":"1","name":"X"}}],
        "relations":[{"type":"performance","direction":"forward","target-type":"work","attributes":["cover"],"work":{"id":"w1","title":"T"}},
        {"type":"remix","direction":"forward","target-type":"recording","recording":{"id":"r1","title":"T","artist-credit":[{"name":"Y","joinphrase":" & "},{"name":"Z"}]}}]})"));
    CHECK(r.cover && r.workIds.size() == 1 && r.remixOf.size() == 1);
    if (!r.remixOf.empty()) CHECK(r.remixOf[0].artist == "Y & Z" && r.remixOf[0].mainArtist == "Y");

    // The work's covers: one per artist, no medleys / partial ones, not the original artist, at most 12.
    auto w = parseWorkRecordings(fixture("mb_work_hbfs.json"), "Daft Punk");
    CHECK(w.covers.size() == 12);
    if (!w.covers.empty()) CHECK(w.covers[0].mainArtist == "Art vs. Science");
    for (const auto& c : w.covers) CHECK(c.mainArtist != "Erock" && c.mainArtist != "jan Misali" && c.mainArtist != "Daft Punk");
    int uminski = 0;
    for (const auto& c : w.covers) uminski += c.mainArtist == "Uminski";
    CHECK(uminski == 1);
    CHECK(!w.originals.empty() && w.originals[0].mainArtist == "Daft Punk");
    CHECK(parseWorkRecordings(fixture("mb_work_hbfs.json"), "Daft Punk", 3).covers.size() == 3);

    // The Spotify link of an artist lookup.
    CHECK(spotifyArtistId(json::parse(R"({"relations":[{"type":"wikidata","url":{"resource":"https://www.wikidata.org/wiki/Q1"}},
        {"type":"free streaming","url":{"resource":"https://open.spotify.com/artist/6RTC1abMgBC7Krg6qJQHJh?si=x"}}]})")) ==
          "spotify:artist:6RTC1abMgBC7Krg6qJQHJh");
    CHECK(spotifyArtistId(json::parse(R"({"relations":[{"url":{"resource":"https://open.spotify.com/album/6RTC1abMgBC7Krg6qJQHJh"}}]})")).empty());
    CHECK(spotifyArtistId(json::parse(R"({"relations":[{"url":{"resource":"https://open.spotify.com/artist/short"}}]})")).empty());
    CHECK(spotifyArtistId(json::object()).empty());

    // Announced release groups: a range search for 2026-12-03.. also matches a bare "2026"; those aren't ahead.
    json rg = fixture("mb_future_release_groups.json");
    rg["release-groups"].push_back(json::parse(R"({"id":"00000000-0000-0000-0000-000000000001","title":"Gelecek",
        "primary-type":"Album","first-release-date":"2027-02-14","score":100,
        "artist-credit":[{"name":"Duman","artist":{"id":"a","name":"Duman"}}]})"));
    auto groups = parseReleaseGroupSearch(rg, false, 100);
    CHECK(groups.size() == 9);
    const int64_t today = app::releases::dayNumber("2026-12-02");
    int ahead = 0;
    for (const auto& g : groups) ahead += app::events::dateAhead(g.firstReleaseDate, today);
    CHECK(ahead == 1);
}

// ---- events -----------------------------------------------------------------------------------------------------------

static Concert concert(std::string id, std::string at, std::string city, std::string venue = {}) {
    Concert c;
    c.id = std::move(id);
    c.title = "T";
    c.startsAt = std::move(at);
    c.city = std::move(city);
    c.venue = std::move(venue);
    return c;
}

static void testEvents() {
    std::printf("events\n");
    using namespace app::events;
    // ISO times.
    CHECK(isoToUnix("2026-12-20T21:00+03:00") == 1797789600);
    CHECK(isoToUnix("2026-12-20T18:00Z") == 1797789600);
    CHECK(isoToUnix("2026-12-20T18:00:00.000Z") == 1797789600);
    CHECK(isoToUnix("2026-12-20T18:00") == 1797789600);
    CHECK(isoToUnix("2026-12-20T13:00-0500") == 1797789600);
    CHECK(isoToUnix("1970-01-02") == 86400);
    CHECK(isoToUnix("2026-13-01") == -1 && isoToUnix("abc") == -1 && isoToUnix("2026-12-10X") == -1 && isoToUnix("") == -1);
    CHECK(isoToUnix("2026-12-10T25:00Z") == -1);
    // Countdowns (minutes rounded up: "0 dk" only when it is out).
    auto cd = countdown(90061);
    CHECK(cd.days == 1 && cd.hours == 1 && cd.minutes == 2);
    cd = countdown(30);
    CHECK(cd.days == 0 && cd.hours == 0 && cd.minutes == 1);
    cd = countdown(-5);
    CHECK(cd.days == 0 && cd.hours == 0 && cd.minutes == 0);
    // Days.
    CHECK(isoDay(app::releases::dayNumber("2026-12-02")) == "2026-12-02");
    CHECK(isoDay(app::releases::dayNumber("2027-01-01") - 1) == "2026-12-31");
    const int64_t today = app::releases::dayNumber("2026-12-02");
    CHECK(dateAhead("2026-12-03", today) && !dateAhead("2026-12-02", today) && !dateAhead("2026-11-30", today));
    CHECK(dateAhead("2027-01", today) && !dateAhead("2026-12", today) && dateAhead("2027", today) && !dateAhead("2026", today));
    CHECK(!dateAhead("", today) && !dateAhead("soon", today));

    // Cities.
    CHECK(foldCity("İstanbul") == "istanbul" && foldCity("ISTANBUL") == "istanbul" && foldCity(" istanbul ") == "istanbul");
    CHECK(foldCity("İzmir") == foldCity("Izmir"));
    CHECK(foldCity("Rio de Janeiro") == "rio de janeiro" && foldCity("St. Louis") == "st louis");
    CHECK(foldCity("Köln") == foldCity("Koln"));
    CHECK(parseCities("İstanbul, Ankara; istanbul ,") == std::vector<std::string>({"istanbul", "ankara"}));
    CHECK(parseCities("").empty() && parseCities(" , ;").empty());
    CHECK(inCities(concert("a", "2027-01-01", "İstanbul"), {"istanbul"}));
    CHECK(!inCities(concert("a", "2027-01-01", "Ankara"), {"istanbul"}));
    CHECK(!inCities(concert("a", "2027-01-01", ""), {"istanbul"}) && !inCities(concert("a", "2027-01-01", "x"), {}));

    // An entry from an artist page: name, avatar, the concerts and how many there are in all.
    catalog::ArtistPage page;
    page.artist.id = "spotify:artist:6RTC1abMgBC7Krg6qJQHJh";
    page.artist.name = "Duman";
    page.artist.images = {{"https://example.com/duman.jpg", 640, 640}};
    page.concerts.push_back(concert("c0", "2026-12-05T19:00+03:00", "İzmir", "Swissotel Büyük Efes, Izmir"));
    page.concerts[0].festival = true;
    for (int i = 1; i < 10; ++i)
        page.concerts.push_back(concert("c" + std::to_string(i), "2026-12-" + std::to_string(10 + i) + "T21:00+03:00", "İstanbul"));
    page.concertsTotal = 13;
    auto e = entryFrom(page, 1000);
    CHECK(e.id == page.artist.id && e.name == "Duman" && e.images.size() == 1 && e.concerts.size() == 10 && e.concertsTotal == 13);
    CHECK(e.upcoming.id.empty() && e.fetchedAt == 1000);
    // The announced release with its time (its track list left out); one without a time is none.
    catalog::ArtistPage prePage;
    prePage.artist.id = "spotify:artist:6zFYqv1mOsgBRQbae3JJ9e";
    prePage.artist.name = "Billy Joel";
    prePage.upcoming.id = "spotify:album:1Q162t1eYPTGNMMeIlPLKg";
    prePage.upcoming.name = "Turnstiles (50th Anniversary Edition)";
    prePage.upcoming.images = {{"https://example.com/640.jpg", 640, 640}, {"https://example.com/300.jpg", 300, 300},
                               {"https://example.com/64.jpg", 64, 64}};
    prePage.upcoming.tracks.resize(2);
    prePage.upcomingAt = "2026-12-10T21:00:00Z";
    auto pre = entryFrom(prePage, 1000);
    CHECK(pre.upcoming.id == "spotify:album:1Q162t1eYPTGNMMeIlPLKg" && pre.upcomingAt == "2026-12-10T21:00:00Z");
    CHECK(pre.upcoming.tracks.empty() && pre.concerts.empty());
    catalog::ArtistPage undated = prePage;
    undated.upcomingAt.clear();
    CHECK(entryFrom(undated, 1000).upcoming.id.empty());

    // The store: put replaces, newest first, JSON round trip, a file round trip; broken entries skipped.
    Store s;
    s.put(e);
    s.put(pre);
    s.put(e);
    CHECK(s.artists.size() == 2 && s.artists[0].id == e.id);
    s.autoCity = "İzmir";
    s.scannedAt = 5;
    s.retryAt = 6;
    s.spotifyIds["duman"] = {"spotify:artist:6RTC1abMgBC7Krg6qJQHJh", 7};
    s.spotifyIds["nobody"] = {"", 8};
    catalog::Album mbAlbum;
    mbAlbum.id = "rg1";
    mbAlbum.name = "Gelecek";
    mbAlbum.firstReleaseDate = "2027-02-14";
    mbAlbum.artists.push_back({"a", "Duman"});
    s.mbUpcoming.push_back(mbAlbum);
    Store back = storeFromJson(toJson(s));
    CHECK(back.artists.size() == 2 && back.autoCity == "İzmir" && back.scannedAt == 5 && back.retryAt == 6);
    CHECK(back.spotifyIds.size() == 2 && back.spotifyIds["nobody"].first.empty() && back.spotifyIds["duman"].second == 7);
    CHECK(back.mbUpcoming.size() == 1 && back.mbUpcoming[0].name == "Gelecek");
    if (const auto* d = back.find(e.id)) {
        CHECK(d->concerts.size() == 10 && d->concertsTotal == 13 && d->concerts[0].venue == "Swissotel Büyük Efes, Izmir");
        CHECK(d->concerts[0].festival && d->concerts[0].city == "İzmir" && d->images.size() == e.images.size());
    } else {
        CHECK(false);
    }
    if (const auto* p = back.find(pre.id)) CHECK(p->upcoming.name == pre.upcoming.name && p->upcomingAt == pre.upcomingAt && p->upcoming.images.size() == 3);
    else CHECK(false);
    CHECK(storeFromJson(json::parse(R"({"v":2,"artists":[]})")).artists.empty());
    CHECK(storeFromJson(json::parse(R"({"v":1,"artists":[{"id":"x"},{"id":"spotify:artist:Q","concerts":[{"id":"c","at":"bad"}]}]})")).artists.size() == 1);
    for (int i = 0; i < 100; ++i) {
        ArtistEntry x;
        x.id = "spotify:artist:" + std::to_string(i);
        s.put(x);
    }
    CHECK(s.artists.size() == kMaxEntries && s.artists[0].id == "spotify:artist:99");
    const fs::path file = g_dir / L"events" / L"artist-events.json";
    CHECK(save(back, file));
    CHECK(load(file).artists.size() == 2 && load(g_dir / L"missing.json").artists.empty());

    // "Yakınındaki konserler": in the cities, not begun (a concert counts for three hours after its start), soonest
    // first, one concert once.
    const int64_t now = isoToUnix("2026-12-10T12:00Z");
    Store n;
    ArtistEntry a1;
    a1.id = "spotify:artist:A";
    a1.name = "A";
    a1.concerts = {concert("c1", "2026-12-20T21:00+03:00", "İstanbul", "Arena"), concert("c2", "2026-12-08T21:00+03:00", "İstanbul"),
                   concert("c3", "2026-12-15T21:00+03:00", "Ankara"), concert("c4", "2026-12-10T13:00+03:00", "Istanbul")};
    ArtistEntry a2;
    a2.id = "spotify:artist:B";
    a2.name = "B";
    a2.concerts = {concert("c1", "2026-12-20T21:00+03:00", "İstanbul", "Arena"), concert("c5", "2026-12-12T20:00+03:00", "istanbul")};
    n.put(a1);
    n.put(a2);
    auto close = nearby(n, {"istanbul"}, now);
    CHECK(close.size() == 3);
    if (close.size() == 3) {
        CHECK(close[0].concert.id == "c4" && close[1].concert.id == "c5" && close[2].concert.id == "c1");
        CHECK(close[1].artistName == "B");
    }
    CHECK(nearby(n, {}, now).empty() && nearby(n, {"izmir"}, now).empty());
    CHECK(nearby(n, {"istanbul", "ankara"}, now, 2).size() == 2);

    // "Yakında": the scanned artists' announced releases still ahead and MusicBrainz' dated after today, soonest
    // first; one per title + artist (the scanned artist's wins).
    Store u;
    ArtistEntry b1;
    b1.id = "spotify:artist:A";
    b1.upcoming.id = "spotify:album:1";
    b1.upcoming.name = "Gelecek";
    b1.upcoming.artists.push_back({"spotify:artist:A", "Duman"});
    b1.upcomingAt = "2027-02-14T00:00:00Z";
    ArtistEntry b2;
    b2.id = "spotify:artist:B";
    b2.upcoming.id = "spotify:album:2";
    b2.upcoming.name = "Out already";
    b2.upcomingAt = "2026-12-01T00:00:00Z";
    ArtistEntry b3;
    b3.id = "spotify:artist:C";
    b3.upcoming.id = "spotify:album:3";
    b3.upcoming.name = "Soon";
    b3.upcomingAt = "2026-12-11T00:00:00Z";
    u.put(b1);
    u.put(b2);
    u.put(b3);
    u.mbUpcoming.push_back(mbAlbum);                       // the same as b1's: left out
    catalog::Album year = mbAlbum;
    year.id = "rg2";
    year.name = "This year";
    year.firstReleaseDate = "2026";                        // MusicBrainz' range match: not ahead
    u.mbUpcoming.push_back(year);
    catalog::Album month = mbAlbum;
    month.id = "rg3";
    month.name = "Next month";
    month.firstReleaseDate = "2027-01";
    u.mbUpcoming.push_back(month);
    auto up = upcoming(u, now, app::releases::dayNumber("2026-12-10"));
    CHECK(up.size() == 3);
    if (up.size() == 3) {
        CHECK(up[0].album.id == "spotify:album:3" && up[1].album.id == "rg3" && up[2].album.id == "spotify:album:1");
        CHECK(up[1].when == isoToUnix("2027-01-01"));
    }

    // An artist page's announced release: the source's, else the nearest dated ahead in its discography.
    auto ofPre = upcomingOf(prePage, app::releases::dayNumber("2026-12-02"));
    CHECK(ofPre && ofPre->album.id == "spotify:album:1Q162t1eYPTGNMMeIlPLKg" && ofPre->at == "2026-12-10T21:00:00Z");
    catalog::ArtistPage mbPage;
    catalog::Album past = mbAlbum, later = mbAlbum, sooner = mbAlbum;
    past.id = "p";
    past.firstReleaseDate = "2020-01-01";
    later.id = "l";
    later.firstReleaseDate = "2027-06";
    sooner.id = "s";
    sooner.firstReleaseDate = "2027-03-01";
    mbPage.albums = {past, later};
    mbPage.singles = {sooner};
    auto ofMb = upcomingOf(mbPage, app::releases::dayNumber("2026-12-02"));
    CHECK(ofMb && ofMb->album.id == "s" && ofMb->at == "2027-03-01");
    mbPage.singles.clear();
    ofMb = upcomingOf(mbPage, app::releases::dayNumber("2026-12-02"));
    CHECK(ofMb && ofMb->album.id == "l");
    mbPage.albums = {past};
    CHECK(!upcomingOf(mbPage, app::releases::dayNumber("2026-12-02")));
}

// ---- songinfo ---------------------------------------------------------------------------------------------------------

static void testSongInfo() {
    std::printf("songinfo\n");
    using namespace app::songinfo;
    setCacheDir(g_dir / L"songinfo");
    clearMemory();

    lyrics::SongFacts f;
    f.source = "genius";
    f.title = "Stronger";
    f.artist = "Kanye West";
    f.url = "https://genius.com/x";
    f.description = "One.\nTwo.";
    f.relations.push_back({Relation::Samples, {{"HBFS", "Daft Punk", "Daft Punk", "https://img/x.jpg", 2001, "https://genius.com/y"}}});
    f.relations.push_back({Relation::CoveredBy, {{"Stronger", "A & B", "A", "", 0, ""}}});
    const int64_t now = 2'000'000'000;
    auto back = fromJson(toJson(f, now), now + 10);
    CHECK(back && back->source == "genius" && back->title == "Stronger" && back->description == "One.\nTwo." && back->url == f.url);
    CHECK(back && back->relations.size() == 2 && back->relations[0].relation == Relation::Samples &&
          back->relations[0].songs[0].year == 2001 && back->relations[0].songs[0].imageUrl == "https://img/x.jpg" &&
          back->relations[1].songs[0].artist == "A & B");
    CHECK(!fromJson(toJson(f, now), now + kFoundTtlSec + 1));                    // expired
    lyrics::SongFacts empty;
    empty.source = "genius";
    CHECK(fromJson(toJson(empty, now), now + kNoneTtlSec - 1).has_value());
    CHECK(!fromJson(toJson(empty, now), now + kNoneTtlSec + 1));
    CHECK(!fromJson("{}", now) && !fromJson("not json", now) && !fromJson(R"({"v":2})", now));

    // MusicBrainz as facts.
    mb::SongRelations rel;
    rel.samples.push_back({"id1", "HBFS", "Daft Punk", "Daft Punk", 0});
    rel.coveredBy.push_back({"id2", "Stronger", "X & Y", "X", 0});
    rel.coveredBy.push_back({"id3", "", "Nobody", "Nobody", 0});   // no title: dropped
    auto m = fromMusicBrainz(rel);
    CHECK(m.source == "musicbrainz" && m.relations.size() == 2 && m.description.empty());
    CHECK(m.relations.size() == 2 && m.relations[0].relation == Relation::Samples && m.relations[1].relation == Relation::CoveredBy);
    CHECK(!m.relations.empty() && m.relations[0].songs[0].url == "https://musicbrainz.org/recording/id1");
    CHECK(m.relations.size() == 2 && m.relations[1].songs.size() == 1);
    CHECK(fromMusicBrainz({}).empty());

    // The chain: Genius' description + MusicBrainz' relations when Genius names none; cached (memory, then disk).
    int geniusCalls = 0, mbCalls = 0;
    Request r;
    r.cacheKey = "spotify:track:A";
    r.genius = [&](const CT&) -> std::optional<lyrics::SongFacts> {
        ++geniusCalls;
        lyrics::SongFacts g;
        g.source = "genius";
        g.description = "About it.";
        return g;
    };
    r.musicbrainz = [&](const CT&) -> std::optional<lyrics::SongFacts> {
        ++mbCalls;
        return m;
    };
    auto got = fetch(r);
    CHECK(got && got->description == "About it." && got->relations.size() == 2 && got->source == "genius,musicbrainz");
    CHECK(geniusCalls == 1 && mbCalls == 1);
    got = fetch(r);
    CHECK(got && geniusCalls == 1 && mbCalls == 1);   // memory
    clearMemory();
    got = fetch(r);
    CHECK(got && got->relations.size() == 2 && geniusCalls == 1);   // disk
    CHECK(fs::exists(g_dir / L"songinfo" / L"spotify_track_A.json"));

    // Genius' relations: MusicBrainz isn't asked.
    Request r2;
    r2.cacheKey = "k2";
    r2.genius = [&](const CT&) -> std::optional<lyrics::SongFacts> { return f; };
    r2.musicbrainz = [&](const CT&) -> std::optional<lyrics::SongFacts> {
        ++mbCalls;
        return m;
    };
    const int before = mbCalls;
    got = fetch(r2);
    CHECK(got && got->source == "genius" && mbCalls == before);

    // Genius failed, MusicBrainz knows nothing: empty, not cached (asked again next time).
    Request r3;
    r3.cacheKey = "k3";
    int asked3 = 0;
    r3.genius = [&](const CT&) -> std::optional<lyrics::SongFacts> {
        ++asked3;
        return std::nullopt;
    };
    r3.musicbrainz = [&](const CT&) -> std::optional<lyrics::SongFacts> { return lyrics::SongFacts{"musicbrainz"}; };
    got = fetch(r3);
    CHECK(got && got->empty());
    got = fetch(r3);
    CHECK(asked3 == 2);
    // Both answered "nothing": cached as nothing.
    Request r4;
    r4.cacheKey = "k4";
    int asked4 = 0;
    r4.genius = [&](const CT&) -> std::optional<lyrics::SongFacts> {
        ++asked4;
        return lyrics::SongFacts{"genius"};
    };
    r4.musicbrainz = [&](const CT&) -> std::optional<lyrics::SongFacts> { return lyrics::SongFacts{"musicbrainz"}; };
    got = fetch(r4);
    got = fetch(r4);
    CHECK(got && got->empty() && asked4 == 1);
    // Nobody could be asked: nullopt; a provider that throws counts as failed.
    Request r5;
    r5.cacheKey = "k5";
    r5.genius = [](const CT&) -> std::optional<lyrics::SongFacts> { throw std::runtime_error("boom"); };
    CHECK(!fetch(r5));

    // Keys and the real chain's shape.
    catalog::Track t;
    t.id = "spotify:track:abc";
    t.name = "Stronger";
    t.artists.push_back({"spotify:artist:k", "Kanye West"});
    CHECK(keyOf(t) == "spotify:track:abc");
    auto req = requestFor(t);
    CHECK(req.cacheKey == "spotify:track:abc" && req.genius && req.musicbrainz);
    t.id.clear();
    CHECK(keyOf(t) == "Stronger|Kanye West");
    t.artists.clear();
    req = requestFor(t);
    CHECK(!req.genius && !req.musicbrainz);
    t.name.clear();
    CHECK(keyOf(t).empty());
}

// ---- live -------------------------------------------------------------------------------------------------------------

static void testLive() {
    std::printf("live (Genius, MusicBrainz)\n");
    struct Song {
        const char* title;
        const char* artist;
        int seconds;
    };
    const Song songs[] = {{"Stronger", "Kanye West", 311},        {"Harder, Better, Faster, Stronger", "Daft Punk", 224},
                          {"Şımarık", "Tarkan", 236},             {"Senden Daha Güzel", "Duman", 257},
                          {"Bir Derdim Var", "mor ve ötesi", 242}, {"Hallelujah", "Jeff Buckley", 414}};
    int geniusKnown = 0, geniusRelated = 0, mbRelated = 0;
    for (const auto& s : songs) {
        auto f = lyrics::geniusSongFacts(s.title, {s.artist});
        std::string groups;
        if (f)
            for (const auto& g : f->relations) groups += std::string(lyrics::relationName(g.relation)) + ":" + std::to_string(g.songs.size()) + " ";
        if (f && !f->empty()) ++geniusKnown;
        if (f && !f->relations.empty()) ++geniusRelated;
        std::printf("  genius %-34s %s  description %zu chars  %s\n", s.title, !f ? "FAILED" : f->empty() ? "unknown" : "found",
                    f ? f->description.size() : 0, groups.c_str());
        try {
            const auto r = mb::songRelations(s.title, s.artist, s.seconds * 1000);
            const auto facts = app::songinfo::fromMusicBrainz(r);
            std::string mg;
            for (const auto& g : facts.relations) mg += std::string(lyrics::relationName(g.relation)) + ":" + std::to_string(g.songs.size()) + " ";
            if (!facts.relations.empty()) ++mbRelated;
            std::printf("      mb %s\n", mg.empty() ? "-" : mg.c_str());
        } catch (const std::exception& e) {
            std::printf("      mb error: %s\n", e.what());
        }
    }
    std::printf("  coverage: Genius knows %d/%zu songs, names related songs for %d; MusicBrainz relations for %d\n",
                geniusKnown, std::size(songs), geniusRelated, mbRelated);
    CHECK(geniusKnown >= 3);

    // MusicBrainz' announced release groups and an artist's Spotify link.
    try {
        const std::vector<std::string> mbids = {"65f4f0c5-ef9e-490c-aee3-909e7ae6b2ab" /* Metallica */,
                                                "cc197bad-dc9c-440d-a5b5-d52ba2e14234" /* Coldplay */,
                                                "64b94289-9474-4d43-8c93-918ccc1920d1" /* Billy Joel */};
        const auto rgs = mb::upcomingReleaseGroups(mbids, app::events::isoDay(app::releases::localToday() + 1));
        int ahead = 0;
        for (const auto& a : rgs) ahead += app::events::dateAhead(a.firstReleaseDate, app::releases::localToday());
        std::printf("  musicbrainz announced: %zu release group(s) matched, %d dated ahead\n", rgs.size(), ahead);
        const std::string link = mb::spotifyArtistOf("65f4f0c5-ef9e-490c-aee3-909e7ae6b2ab");
        std::printf("  musicbrainz Spotify link of Metallica: %s\n", link.empty() ? "-" : link.c_str());
        CHECK(link == "spotify:artist:2ye2Wgw4gimLv2eAKyk1NB");
    } catch (const std::exception& e) {
        std::printf("  musicbrainz error: %s\n", e.what());
    }
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    g_dir = fs::path(tmp) / (L"shadetube_artistinfo_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", g_dir.c_str());   // before anything asks paths::appData()

    testGenius();
    testMusicBrainz();
    testEvents();
    testSongInfo();
    if (argc > 1 && std::string(argv[1]) == "live") testLive();

    fs::remove_all(g_dir, ec);
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall artistinfo checks passed\n");
    return 0;
}
