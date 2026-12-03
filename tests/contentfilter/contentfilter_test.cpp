// Developer test for İçerik filtreleri (app/ContentFilter) and genres (app/Genres), offline:
//   parse      the AI list's shapes: CSV with a header (quotes, commas in names, BOM, CRLF, duplicates, junk rows),
//              one link / URI / id per line (comments), JSON (Spicetify's trashbin, loved.music's, arrays)
//   ids        spotifyArtistId: URIs, open.spotify.com links (intl, ?si=), bare ids, junk; foldName
//   match      by Spotify id only for Spotify credits; weak name matches for other catalogs (not ambiguous / short
//              names); entries without ids match by name
//   override   "Yapay zekâ değil" / "Yapay zekâ olarak işaretle": by id, by name across catalogs, the store file,
//              a damaged file kept as .bad
//   policy     keepOutOfPicks / skipsInPlayback / markAi / hideAi / dropHidden for off / mark / hide and the explicit
//              setting, with the kara liste; revision and listeners
//   picking    a radio answer filtered as Radio's usableTracks does, smart shuffle candidates with the same predicate
//   surfaces   search results under "Gizle" (the top result too), Home / new releases cards (albums, artists, songs,
//              playlists) kept out of picks, listVerdict without corrections
//   cache      refreshDue, acceptable, the cache files' round trip; fetchAiList with canned answers (fallback source,
//              304, a truncated answer keeps the copy in use)
//   genres     keys, labels, tag values (ID3v1 codes, separators), aggregation, the artist-genre store
//   contentfilter_test [live]   (live: fetch the real list once and match a few known artists)
#include "app/Blacklist.h"
#include "app/ContentFilter.h"
#include "app/Genres.h"
#include "app/SmartMix.h"
#include "core/Utf.h"

#include "../TestEnv.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
using catalog::ArtistRef;
using catalog::Track;
namespace fs = std::filesystem;
namespace f = st::app::filters;

namespace {

int g_failures = 0;
fs::path g_dir;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

constexpr int64_t kDay = 86'400;
constexpr int64_t kNow = 1'796'000'000;   // 2026-11-29 (UTC)

// Made-up ids in Spotify's shape (22 base62 characters).
const char* kIdA = "0AAAAAAAAAAAAAAAAAAAAA";
const char* kIdB = "1BBBBBBBBBBBBBBBBBBBBB";
const char* kIdC = "2CCCCCCCCCCCCCCCCCCCCC";
const char* kIdD = "3DDDDDDDDDDDDDDDDDDDDD";
const char* kIdE = "4EEEEEEEEEEEEEEEEEEEEE";
const char* kIdReal = "9RRRRRRRRRRRRRRRRRRRRR";   // a real artist who shares a listed name

std::string sp(const char* id) { return std::string("spotify:artist:") + id; }

Track track(std::string id, std::string name, std::vector<ArtistRef> artists, bool explicitContent = false) {
    Track t;
    t.id = std::move(id);
    t.name = std::move(name);
    t.artists = std::move(artists);
    t.explicitContent = explicitContent;
    t.playable = true;
    return t;
}

// The list most tests use: CennoxX's layout.
std::string sampleCsv() {
    std::string s = "\xEF\xBB\xBF" "artist,id\r\n";
    s += std::string("Velvet Dawn,") + kIdA + "\r\n";
    s += std::string("Breaking Rust,") + kIdB + "\r\n";
    s += std::string("Sunset, Inc.,") + kIdC + "\r\n";             // an unquoted name with a comma
    s += std::string("\"Quoted \"\"Band\"\"\",") + kIdD + "\r\n";  // quotes
    s += std::string("Aurora,") + kIdE + "\r\n";                   // two profiles named "Aurora": ambiguous
    s += std::string("aurora,") + "5FFFFFFFFFFFFFFFFFFFFF" + "\r\n";
    s += std::string("Ai,") + "6GGGGGGGGGGGGGGGGGGGGG" + "\r\n";   // too short for a name match
    s += std::string("Velvet Dawn,") + kIdA + "\r\n";              // a duplicate row
    s += "Broken row without id,not-an-id\r\n";                    // junk
    s += "\r\n";
    return s;
}

void testParse() {
    std::printf("== parse\n");
    {
        size_t skipped = 0;
        const f::AiList l = f::parseAiList(sampleCsv(), &skipped);
        CHECK(l.entries == 7);
        CHECK(l.ids.size() == 7);
        CHECK(skipped == 1);
        CHECK(l.hasId(kIdA) && l.hasId(kIdC) && l.hasId(kIdD) && l.hasId("5FFFFFFFFFFFFFFFFFFFFF"));
        CHECK(!l.hasId(kIdReal) && !l.hasId("short") && !l.hasId(""));
        CHECK(l.hasWeakName("velvet dawn") && l.hasWeakName("sunset, inc.") && l.hasWeakName("quoted \"band\""));
        CHECK(!l.hasWeakName("aurora"));   // two listed profiles share it
        CHECK(!l.hasWeakName("ai"));       // too short
        CHECK(l.nameOnly.empty());
        CHECK(l.memoryBytes() > 0);
    }
    {   // eye-wave's ai-list.txt: one link per line
        const std::string txt = std::string("# AI artists\n! comment\nhttps://open.spotify.com/artist/") + kIdA +
                                "\nhttps://open.spotify.com/intl-de/artist/" + kIdB + "?si=abc123\nspotify:artist:" + kIdC +
                                "\n" + kIdD + "\nnot a link\n\n";
        size_t skipped = 0;
        const f::AiList l = f::parseAiList(txt, &skipped);
        CHECK(l.entries == 4 && skipped == 1);
        CHECK(l.hasId(kIdA) && l.hasId(kIdB) && l.hasId(kIdC) && l.hasId(kIdD));
        CHECK(l.weakNames.empty());
    }
    {   // Spicetify trashbin
        const std::string j = std::string(R"({"songs":{},"artists":{"spotify:artist:)") + kIdA + R"(":true,"spotify:artist:)" +
                              kIdB + R"(":false}})";
        const f::AiList l = f::parseAiList(j);
        CHECK(l.entries == 1 && l.hasId(kIdA) && !l.hasId(kIdB));
    }
    {   // loved.music's JSON and plain arrays
        const std::string j = std::string(R"({"artists":[{"name":"Velvet Dawn","spotify":{"artistId":")") + kIdA +
                              R"("}},{"name":"Name Only Project"},{"name":"X","spotify":")" + sp(kIdB) + R"("}]})";
        const f::AiList l = f::parseAiList(j);
        CHECK(l.entries == 3 && l.hasId(kIdA) && l.hasId(kIdB) && l.hasNameOnly("name only project"));
        const f::AiList a = f::parseAiList(std::string(R"([")") + sp(kIdC) + R"(", {"id":")" + kIdD + R"(","name":"Dee"}])");
        CHECK(a.entries == 2 && a.hasId(kIdC) && a.hasId(kIdD));
    }
    {   // other headers, a name-only CSV, columns swapped
        const f::AiList l = f::parseAiList(std::string("spotify_id,name,added\n") + kIdA + ",Velvet Dawn,2026-01-01\n,Lonely Name,\n");
        CHECK(l.entries == 2 && l.hasId(kIdA) && l.hasNameOnly("lonely name"));
        CHECK(f::parseAiList("").entries == 0);
        CHECK(f::parseAiList("{broken json").entries == 0);
    }
}

void testIds() {
    std::printf("== ids\n");
    CHECK(f::spotifyArtistId(sp(kIdA)) == kIdA);
    CHECK(f::spotifyArtistId(std::string("https://open.spotify.com/artist/") + kIdA + "?si=x") == kIdA);
    CHECK(f::spotifyArtistId(std::string("  https://open.spotify.com/intl-tr/artist/") + kIdA + "  ") == kIdA);
    CHECK(f::spotifyArtistId(kIdA) == kIdA);
    CHECK(f::spotifyArtistId(std::string("spotify:track:") + kIdA).empty());
    CHECK(f::spotifyArtistId("https://open.spotify.com/artist/tooShort").empty());
    CHECK(f::spotifyArtistId("").empty());
    CHECK(f::foldName("  Velvet   DAWN ") == "velvet dawn");
    CHECK(f::foldName("Şebnem Ferah") == f::foldName("sebnem ferah"));
    CHECK(f::foldName("İLHAN") == f::foldName("ilhan"));
}

void testMatch() {
    std::printf("== match\n");
    f::setAiList(std::make_shared<f::AiList>(f::parseAiList(sampleCsv())));
    using V = f::AiVerdict;
    CHECK(f::aiVerdict({sp(kIdA), "Velvet Dawn"}) == V::Listed);
    CHECK(f::aiVerdict({sp(kIdReal), "Velvet Dawn"}) == V::No);           // a Spotify artist: never by name
    CHECK(f::aiVerdict({"ytm:artist:UCxyz", "Velvet Dawn"}) == V::Name);   // other catalogs: weak
    CHECK(f::aiVerdict({"", "velvet  dawn"}) == V::Name);                  // a plain-text credit
    CHECK(f::aiVerdict({"6a7b8c9d-0000-1111-2222-333344445555", "Breaking Rust"}) == V::Name);   // MusicBrainz
    CHECK(f::aiVerdict({"ytm:artist:UCabc", "Aurora"}) == V::No);          // ambiguous name
    CHECK(f::aiVerdict({"", "Ai"}) == V::No);                              // short name
    CHECK(f::aiVerdict({"", ""}) == V::No);
    const Track listed = track("spotify:track:t1", "Song", {{sp(kIdReal), "Real"}, {sp(kIdA), "Velvet Dawn"}});
    const Track weak = track("yt:abc", "Song", {{"", "Velvet Dawn"}});
    const Track clean = track("spotify:track:t2", "Song", {{sp(kIdReal), "Velvet Dawn"}});
    CHECK(f::isAiTrack(listed) && f::likelyAiTrack(listed));
    CHECK(!f::isAiTrack(weak) && f::likelyAiTrack(weak));
    CHECK(!f::isAiTrack(clean) && !f::likelyAiTrack(clean));
    // A list without ids: its names match every catalog, Spotify too.
    f::setAiList(std::make_shared<f::AiList>(f::parseAiList("artist\nName Only Project\n")));
    CHECK(f::aiVerdict({sp(kIdReal), "Name Only Project"}) == V::Listed);
    CHECK(f::aiVerdict({"ytm:artist:UC1", "name only project"}) == V::Listed);
    f::setAiList(nullptr);
    CHECK(f::aiVerdict({sp(kIdA), "Velvet Dawn"}) == V::No);
}

void testOverrides() {
    std::printf("== override\n");
    const fs::path file = g_dir / L"content-filters.json";
    f::setStoreFile(file);
    f::setAiList(std::make_shared<f::AiList>(f::parseAiList(sampleCsv())));
    using V = f::AiVerdict;
    f::setCorrection({sp(kIdA), "Velvet Dawn"}, false);   // "Yapay zekâ değil"
    CHECK(f::aiVerdict({sp(kIdA), "Velvet Dawn"}) == V::MarkedNotAi);
    CHECK(f::aiVerdict({"ytm:artist:UC1", "Velvet Dawn"}) == V::MarkedNotAi);   // across catalogs by name
    CHECK(f::aiVerdict({sp(kIdReal), "Velvet Dawn"}) == V::No);                // same catalog, another id: no
    f::setCorrection({sp(kIdReal), "Someone Real"}, true);  // "Yapay zekâ olarak işaretle"
    CHECK(f::aiVerdict({sp(kIdReal), "Someone Real"}) == V::MarkedAi);
    CHECK(f::isAiArtist({sp(kIdReal), "Someone Real"}));
    f::setCorrection({"", "Plain Credit"}, true);
    CHECK(f::aiVerdict({"ytm:artist:UC9", "plain credit"}) == V::MarkedAi);
    CHECK(f::corrections().size() == 3 && f::corrections().front().name == "Plain Credit");
    // The store: reloaded from the file.
    f::setStoreFile(file);
    CHECK(f::corrections().size() == 3);
    CHECK(f::aiVerdict({sp(kIdA), "Velvet Dawn"}) == V::MarkedNotAi);
    // Cleared: the list decides again.
    f::setCorrection({sp(kIdA), "Velvet Dawn"}, std::nullopt);
    CHECK(f::aiVerdict({sp(kIdA), "Velvet Dawn"}) == V::Listed);
    CHECK(f::corrections().size() == 2);
    // A damaged file: kept as .bad, the corrections start empty.
    { std::ofstream(file, std::ios::trunc) << "{\"artists\": 5"; }
    f::setStoreFile(file);
    CHECK(f::corrections().empty());
    CHECK(fs::exists(g_dir / L"content-filters.json.bad"));
    f::setCorrection({"", "Plain Credit"}, std::nullopt);   // nothing to clear: no write, no crash
}

void testPolicy() {
    std::printf("== policy\n");
    blacklist::setStoreFile(g_dir / L"blacklist.json");
    f::setStoreFile(g_dir / L"content-filters-policy.json");
    f::setAiList(std::make_shared<f::AiList>(f::parseAiList(sampleCsv())));
    static int notified = 0;   // static: the listener stays registered after this function returns
    f::onChanged([] { ++notified; });
    const Track ai = track("spotify:track:ai", "AI Song", {{sp(kIdA), "Velvet Dawn"}});
    const Track weak = track("yt:weak", "Weak", {{"ytm:artist:UC1", "Breaking Rust"}});
    const Track expl = track("spotify:track:ex", "Explicit", {{sp(kIdReal), "Rapper"}}, true);
    const Track plain = track("spotify:track:ok", "Fine", {{sp(kIdReal), "Rapper"}});
    const Track blocked = track("spotify:track:bl", "Blocked", {{"spotify:artist:blockedartist00000000", "Blocked Artist"}});
    blacklist::setArtistBlocked("spotify:artist:blockedartist00000000", "Blocked Artist", true);

    CHECK(f::aiModeFrom("mark") == f::AiMode::Mark && f::aiModeFrom("hide") == f::AiMode::Hide);
    CHECK(f::aiModeFrom("") == f::AiMode::Off && f::aiModeFrom("bogus") == f::AiMode::Off);
    CHECK(std::strcmp(f::aiModeName(f::AiMode::Hide), "hide") == 0);

    f::setPolicy({f::AiMode::Off, false});
    CHECK(!f::keepOutOfPicks(ai) && !f::keepOutOfPicks(weak) && !f::keepOutOfPicks(expl) && !f::keepOutOfPicks(plain));
    CHECK(f::keepOutOfPicks(blocked) && f::skipsInPlayback(blocked));
    CHECK(!f::markAi(ai) && !f::hideAi(ai));

    const uint64_t rev = f::revision();
    const int before = notified;
    f::setPolicy({f::AiMode::Mark, false});
    CHECK(f::revision() != rev && notified == before + 1);
    f::setPolicy({f::AiMode::Mark, false});   // unchanged: no notification
    CHECK(notified == before + 1);
    CHECK(f::keepOutOfPicks(ai) && f::keepOutOfPicks(weak) && !f::keepOutOfPicks(plain));
    CHECK(!f::skipsInPlayback(ai));            // AI songs are kept out of picks, not skipped in the user's own lists
    CHECK(f::markAi(ai) && !f::markAi(weak) && !f::hideAi(ai));
    CHECK(f::markAi(ArtistRef{sp(kIdA), "Velvet Dawn"}));

    f::setPolicy({f::AiMode::Hide, true});
    CHECK(f::hideAi(ai) && !f::hideAi(weak) && f::hideAi(ArtistRef{sp(kIdA), "Velvet Dawn"}));
    CHECK(f::hideAi(std::vector<ArtistRef>{{sp(kIdReal), "Real"}, {sp(kIdA), "Velvet Dawn"}}));
    CHECK(f::explicitSkipped(expl) && f::keepOutOfPicks(expl) && f::skipsInPlayback(expl));
    CHECK(!f::explicitSkipped(plain) && !f::skipsInPlayback(plain));
    std::vector<Track> list{ai, weak, expl, plain};
    CHECK(f::dropHidden(list) == 1 && list.size() == 3 && list[0].id == "yt:weak");

    // "Yapay zekâ değil" lifts every effect.
    f::setCorrection({sp(kIdA), "Velvet Dawn"}, false);
    CHECK(!f::keepOutOfPicks(ai) && !f::markAi(ai) && !f::hideAi(ai));
    f::setCorrection({sp(kIdA), "Velvet Dawn"}, std::nullopt);

    // The kara liste's changes count in the revision too.
    const uint64_t r2 = f::revision();
    blacklist::setArtistBlocked("spotify:artist:blockedartist00000000", "Blocked Artist", false);
    CHECK(f::revision() != r2 && !f::keepOutOfPicks(blocked));
}

void testPicking() {
    std::printf("== picking (radio / autoplay / smart shuffle)\n");
    f::setPolicy({f::AiMode::Mark, true});
    f::setAiList(std::make_shared<f::AiList>(f::parseAiList(sampleCsv())));
    blacklist::setArtistBlocked("spotify:artist:blockedartist00000000", "Blocked Artist", true);
    // A radio answer, filtered the way Radio's usableTracks() does.
    std::vector<Track> answer{
        track("spotify:track:1", "Human 1", {{sp(kIdReal), "Real Band"}}),
        track("spotify:track:2", "AI 1", {{sp(kIdA), "Velvet Dawn"}}),
        track("spotify:track:3", "Explicit 1", {{sp(kIdReal), "Real Band"}}, true),
        track("spotify:track:4", "Blocked 1", {{"spotify:artist:blockedartist00000000", "Blocked Artist"}}),
        track("spotify:track:5", "Feat AI", {{sp(kIdReal), "Real Band"}, {sp(kIdB), "Breaking Rust"}}),
        track("yt:6", "YT weak AI", {{"ytm:artist:UCq", "Breaking Rust"}}),
        track("spotify:track:7", "Human 2", {{sp(kIdReal), "Real Band"}}),
    };
    std::vector<Track> usable;
    for (const auto& t : answer)
        if (t.playable && !t.name.empty() && !f::keepOutOfPicks(t)) usable.push_back(t);
    CHECK(usable.size() == 2 && usable[0].id == "spotify:track:1" && usable[1].id == "spotify:track:7");
    // Smart shuffle / "Geliştir": the same predicate.
    smartmix::Exclusions none;
    const auto picks = smartmix::candidates(answer, none, [](const Track& t) { return f::keepOutOfPicks(t); }, 42);
    CHECK(picks.size() == 2);
    // Everything allowed: all seven are candidates (the blocked one stays out: the kara liste is always on).
    f::setPolicy({f::AiMode::Off, false});
    const auto all = smartmix::candidates(answer, none, [](const Track& t) { return f::keepOutOfPicks(t); }, 42);
    CHECK(all.size() == 6);
    blacklist::setArtistBlocked("spotify:artist:blockedartist00000000", "Blocked Artist", false);
}

void testSurfaces() {
    std::printf("== surfaces (search, Home cards, new releases)\n");
    f::setAiList(std::make_shared<f::AiList>(f::parseAiList(sampleCsv())));
    catalog::SearchResults r;
    r.tracks = {track("spotify:track:ai", "AI", {{sp(kIdA), "Velvet Dawn"}}), track("spotify:track:ok", "OK", {{sp(kIdReal), "Real"}})};
    catalog::Album aiAlbum;
    aiAlbum.id = "spotify:album:ai";
    aiAlbum.artists = {{sp(kIdB), "Breaking Rust"}};
    catalog::Album okAlbum;
    okAlbum.id = "spotify:album:ok";
    okAlbum.artists = {{sp(kIdReal), "Real"}};
    r.albums = {aiAlbum, okAlbum};
    catalog::Artist aiArtist;
    aiArtist.id = sp(kIdA);
    aiArtist.name = "Velvet Dawn";
    catalog::Artist okArtist;
    okArtist.id = sp(kIdReal);
    okArtist.name = "Real";
    r.artists = {aiArtist, okArtist};
    r.topResult = sp(kIdA);

    f::setPolicy({f::AiMode::Mark, false});   // "İşaretle": search keeps everything (marked)
    catalog::SearchResults marked = r;
    f::dropHidden(marked);
    CHECK(marked.tracks.size() == 2 && marked.albums.size() == 2 && marked.artists.size() == 2 && marked.topResult == sp(kIdA));
    f::setPolicy({f::AiMode::Hide, false});
    catalog::SearchResults hidden = r;
    f::dropHidden(hidden);
    CHECK(hidden.tracks.size() == 1 && hidden.tracks[0].id == "spotify:track:ok");
    CHECK(hidden.albums.size() == 1 && hidden.albums[0].id == "spotify:album:ok");
    CHECK(hidden.artists.size() == 1 && hidden.artists[0].id == sp(kIdReal));
    CHECK(hidden.topResult.empty());   // the top hit was the AI artist

    // Home / new releases: cards (a weak name match counts for picks, an album by its artists).
    using K = catalog::CardItem::Kind;
    std::vector<catalog::CardItem> shelf(5);
    shelf[0].kind = K::Album;
    shelf[0].artists = {{sp(kIdA), "Velvet Dawn"}};
    shelf[1].kind = K::Artist;
    shelf[1].id = "ytm:artist:UCx";
    shelf[1].title = "Breaking Rust";   // another catalog: a weak name match
    shelf[2].kind = K::Track;
    shelf[2].track = track("spotify:track:ex", "Explicit", {{sp(kIdReal), "Real"}}, true);
    shelf[3].kind = K::Playlist;       // a playlist without artists stays
    shelf[4].kind = K::Album;
    shelf[4].artists = {{sp(kIdReal), "Real"}};
    f::setPolicy({f::AiMode::Mark, false});
    std::vector<catalog::CardItem> picks = shelf;
    CHECK(f::dropKeptOut(picks) == 2 && picks.size() == 3);
    f::setPolicy({f::AiMode::Mark, true});   // the explicit song card too
    picks = shelf;
    CHECK(f::dropKeptOut(picks) == 3 && picks.size() == 2 && picks[0].kind == K::Playlist);
    f::setPolicy({f::AiMode::Off, false});
    picks = shelf;
    CHECK(f::dropKeptOut(picks) == 0);
    f::setPolicy({f::AiMode::Mark, false});
    std::vector<catalog::Album> releases{aiAlbum, okAlbum};
    CHECK(f::dropKeptOut(releases) == 1 && releases[0].id == "spotify:album:ok");
    std::vector<catalog::Artist> similar{aiArtist, okArtist};
    CHECK(f::dropKeptOut(similar) == 1 && similar[0].name == "Real");

    // listVerdict ignores the user's corrections (the settings show both).
    f::setStoreFile(g_dir / L"content-filters-surfaces.json");
    f::setCorrection({sp(kIdA), "Velvet Dawn"}, false);
    CHECK(f::listVerdict({sp(kIdA), "Velvet Dawn"}) == f::AiVerdict::Listed);
    CHECK(f::aiVerdict({sp(kIdA), "Velvet Dawn"}) == f::AiVerdict::MarkedNotAi);
    CHECK(f::listVerdict({"ytm:artist:UCx", "Breaking Rust"}) == f::AiVerdict::Name);
    CHECK(f::listVerdict({sp(kIdReal), "Breaking Rust"}) == f::AiVerdict::No);   // a Spotify credit: by id only
    f::setCorrection({sp(kIdA), "Velvet Dawn"}, std::nullopt);
    f::setPolicy({f::AiMode::Off, false});
}

void testCache() {
    std::printf("== cache / fetch\n");
    f::AiListMeta m;
    CHECK(f::refreshDue(m, kNow));                                    // never fetched
    m.fetchedAt = kNow - 2 * kDay;
    m.checkedAt = m.fetchedAt;
    CHECK(!f::refreshDue(m, kNow));                                   // fresh
    m.fetchedAt = kNow - 8 * kDay;
    m.checkedAt = m.fetchedAt;
    CHECK(f::refreshDue(m, kNow));                                    // a week old
    m.checkedAt = kNow - 3600;
    CHECK(!f::refreshDue(m, kNow));                                   // failed an hour ago: wait
    m.checkedAt = kNow - 7 * 3600;
    CHECK(f::refreshDue(m, kNow));
    m.fetchedAt = kNow + 30 * kDay;                                   // clock went back
    m.checkedAt = 0;
    CHECK(f::refreshDue(m, kNow));

    f::AiList big;
    big.entries = 1000;
    f::AiList small;
    small.entries = 400;
    f::AiList tiny;
    tiny.entries = 10;
    CHECK(f::acceptable(big, 0) && f::acceptable(big, 1500) && !f::acceptable(small, 1000) && !f::acceptable(tiny, 0));

    const fs::path cache = g_dir / L"cache";
    CHECK(f::saveAiListText(cache, sampleCsv()));
    const auto text = f::loadAiListText(cache);
    CHECK(text && *text == sampleCsv());
    f::AiListMeta w{kNow, kNow, "CennoxX/spotify-ai-blocker", "\"etag-1\"", 7, ""};
    CHECK(f::saveAiListMeta(cache, w));
    const f::AiListMeta r = f::loadAiListMeta(cache);
    CHECK(r.fetchedAt == kNow && r.source == w.source && r.etag == w.etag && r.entries == 7 && r.error.empty());
    CHECK(f::loadAiListMeta(g_dir / L"nowhere").fetchedAt == 0);
    CHECK(!f::loadAiListText(g_dir / L"nowhere"));

    // A list of 60 made-up ids (enough to be accepted).
    std::string csv = "artist,id\n";
    for (int i = 0; i < 60; ++i) {
        char id[23];
        std::snprintf(id, sizeof id, "%022d", i);
        csv += "Artist " + std::to_string(i) + "," + id + "\n";
    }
    const auto& sources = f::aiListSources();
    CHECK(sources.size() >= 2);
    std::vector<std::string> asked;
    // The first source is down: the second one serves.
    auto down = [&](const std::string& url, const std::string& etag) {
        asked.push_back(url + "|" + etag);
        f::HttpAnswer a;
        if (url == sources[0].url) a.error = "timeout";
        else a = {200, csv, "\"e2\"", ""};
        return a;
    };
    auto res = f::fetchAiList({}, 0, kNow, down);
    CHECK(res.kind == f::FetchResult::Kind::Updated && res.list && res.list->entries == 60);
    CHECK(res.meta.source == sources[1].name && res.meta.etag == "\"e2\"" && res.meta.fetchedAt == kNow);
    CHECK(asked.size() == 2);
    // The copy in use answers 304 with its ETag.
    asked.clear();
    f::AiListMeta inUse{kNow - 8 * kDay, kNow - 8 * kDay, sources[0].name, "\"e1\"", 60, ""};
    auto same = [&](const std::string& url, const std::string& etag) {
        asked.push_back(url + "|" + etag);
        f::HttpAnswer a;
        a.status = etag == "\"e1\"" ? 304 : 500;
        return a;
    };
    res = f::fetchAiList(inUse, 60, kNow, same);
    CHECK(res.kind == f::FetchResult::Kind::Unchanged && res.meta.fetchedAt == kNow && res.meta.checkedAt == kNow);
    CHECK(asked.size() == 1 && asked[0] == std::string(sources[0].url) + "|\"e1\"");
    // A truncated answer from every source: the copy in use stays, the error is kept.
    auto truncated = [&](const std::string&, const std::string&) { return f::HttpAnswer{200, "artist,id\nX,0AAAAAAAAAAAAAAAAAAAAA\n", "", ""}; };
    res = f::fetchAiList(inUse, 5000, kNow, truncated);
    CHECK(res.kind == f::FetchResult::Kind::Failed && !res.meta.error.empty());
    CHECK(res.meta.fetchedAt == inUse.fetchedAt && res.meta.checkedAt == kNow);
    CHECK(!f::refreshDue(res.meta, kNow + 3600) && f::refreshDue(res.meta, kNow + 7 * 3600));
}

void testGenres() {
    std::printf("== genres\n");
    namespace g = genres;
    CHECK(g::key("Hip-Hop") == "hip hop" && g::key("hip  hop") == "hip hop" && g::key("HIP_HOP") == "hip hop");
    CHECK(g::key("Türkçe Pop") == g::key("turkce pop"));
    CHECK(g::key("").empty() && g::key("  ").empty() && g::key("17").empty());
    CHECK(g::label("turkish rock") == "Turkish Rock" && g::label("r&b") == "R&B" && g::label("J-Pop") == "J-Pop");
    CHECK(g::label("hip hop") == "Hip Hop");
    CHECK(std::string(g::id3v1(17)) == "Rock" && std::string(g::id3v1(191)) == "Psybient" && !g::id3v1(192) && !g::id3v1(-1));
    auto v = g::split("Rock; Pop / Indie,rock");
    CHECK(v.size() == 3 && v[0] == "Rock" && v[1] == "Pop" && v[2] == "Indie");
    v = g::split("(17)");
    CHECK(v.size() == 1 && v[0] == "Rock");
    v = g::split("(17)Hard Rock");
    CHECK(v.size() == 1 && v[0] == "Hard Rock");
    v = g::split("(RX)");
    CHECK(v.empty());
    v = g::split("13");
    CHECK(v.size() == 1 && v[0] == "Pop");
    v = g::split(std::string("Jazz\0Blues", 10));
    CHECK(v.size() == 2 && v[1] == "Blues");
    v = g::splitAll({"Rock", "rock", "Metal; Hard Rock"});
    CHECK(v.size() == 3);
    CHECK(g::has({"Hip-Hop", "Pop"}, "hip hop") && !g::has({"Pop"}, "rock"));

    const auto counts = g::aggregate({{"rock", "Pop"}, {"Rock"}, {"Rock", "rock", "Jazz"}, {"pop"}, {}, {"Jazz"}, {"Folk"}}, 1, 30);
    CHECK(counts.size() == 4);
    CHECK(!counts.empty() && counts[0].key == "rock" && counts[0].items == 3 && counts[0].label == "Rock");
    CHECK(counts.size() > 2 && counts[1].key == "jazz" && counts[2].key == "pop" && counts[2].label == "Pop");
    CHECK(g::aggregate({{"rock"}, {"rock"}, {"jazz"}}, 2).size() == 1);
    CHECK(g::aggregate({{"a1x"}, {"b2x"}, {"c3x"}}, 1, 2).size() == 2);

    g::ArtistGenres store;
    const ArtistRef duman{"spotify:artist:duman", "Duman"};
    CHECK(!store.find(duman));
    store.set({"", "Duman"}, {"Turkish Rock", "Alternative Rock"}, kNow, "musicbrainz");   // learnt by name
    CHECK(store.find(duman) && store.find(duman)->genres.size() == 2);                    // serves the Spotify credit
    CHECK(store.find({"ytm:artist:UC2", "DUMAN"}));
    store.set({"mbid-1", "Aurora"}, {"Electropop"}, kNow, "musicbrainz");
    CHECK(store.find({"mbid-1", ""}) && store.find({"", "Aurora"}));   // an id answer fills an empty name slot
    store.set({"mbid-2", "Aurora"}, {"Folk"}, kNow, "musicbrainz");
    CHECK(store.find({"", "Aurora"})->genres[0] == "Electropop");      // ... but does not overwrite one
    store.set({"", "Nobody"}, {}, kNow - 40 * kDay, "musicbrainz");     // looked up, none found
    CHECK(store.fresh(duman, kNow, 30 * kDay) && !store.fresh({"", "Nobody"}, kNow, 30 * kDay));
    CHECK(!store.fresh({"", "Unknown"}, kNow, 30 * kDay));
    const uint64_t rev = store.revision();
    store.set({"", "Duman"}, {"Turkish Rock", "Alternative Rock"}, kNow, "musicbrainz");
    CHECK(store.revision() == rev);   // the same answer again
    const fs::path file = g_dir / L"artist-genres.json";
    CHECK(store.save(file));
    g::ArtistGenres back;
    CHECK(back.load(file) && back.size() == store.size());
    CHECK(back.find(duman) && back.find(duman)->genres[0] == "Turkish Rock" && back.find(duman)->source == "musicbrainz");
    { std::ofstream(file, std::ios::trunc) << "not json"; }
    CHECK(!back.load(file) && back.size() == 0);
}

void live() {
    std::printf("== live (the real list)\n");
    const auto r = f::fetchAiList({}, 0, std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch()).count());
    std::printf("  source %s, %zu entries, error \"%s\"\n", r.meta.source.c_str(), r.meta.entries, r.meta.error.c_str());
    CHECK(r.kind == f::FetchResult::Kind::Updated && r.list && r.list->entries > 1000);
    if (!r.list) return;
    std::printf("  %zu ids, %zu weak names, %zu name-only, ~%zu KB\n", r.list->ids.size(), r.list->weakNames.size(),
                r.list->nameOnly.size(), r.list->memoryBytes() / 1024);
    f::setAiList(r.list);
    // The Velvet Sundown (the widely reported AI band) is on every list; Radiohead is not.
    CHECK(f::aiVerdict({"spotify:artist:2GRtyAXWUiisGYub5SGMrb", "The Velvet Sundown"}) == f::AiVerdict::Listed);
    CHECK(f::aiVerdict({"spotify:artist:4Z8W4fKeB5YxbusRsdQVPb", "Radiohead"}) == f::AiVerdict::No);
    CHECK(f::aiVerdict({"ytm:artist:UCx", "Radiohead"}) == f::AiVerdict::No);
}

} // namespace

int main(int argc, char** argv) {
    st::testenv::utf8Console();
    g_dir = st::testenv::tempDir() / (L"st_contentfilter_" + std::to_wstring(st::testenv::pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    // Never the real profile: everything this test writes goes to its temp folder.
    st::testenv::setEnv("SHADETUBE_DATA_DIR", g_dir / L"profile");

    const bool liveMode = argc > 1 && std::strcmp(argv[1], "live") == 0;
    const auto t0 = std::chrono::steady_clock::now();
    testParse();
    testIds();
    testMatch();
    testOverrides();
    testPolicy();
    testPicking();
    testSurfaces();
    testCache();
    testGenres();
    if (liveMode) live();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    fs::remove_all(g_dir, ec);
    std::printf("\n%s (%d failure%s, %lld ms)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures, g_failures == 1 ? "" : "s",
                static_cast<long long>(ms));
    return g_failures ? 1 : 0;
}
