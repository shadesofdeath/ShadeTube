// Developer test for rule-based playlists (app/RuleLists) and the BPM store (app/BpmStore), offline:
//   json         definitions round-trip exactly; hostile / foreign / newer files; unknown fields and operators dropped;
//                limits clamped; the rule cap
//   pool         de-duplication by id and by song identity across slices, the copy that plays, merged facts (year,
//                added, liked date, playlists, local, explicit), playlists known to the pool
//   rules        every field and operator (text folding incl. Turkish İ / ı, several artists, numbers with unknown
//                values, dates "in the last N days" / never played, booleans, playlists, catalogs, BPM), all / any,
//                groups, unfinished rows ignored, sources
//   order        every sort key (unknown values last both ways), random stable for a day and keyed by song, limits by
//                count and by minutes
//   incremental  an identical slice is no change, replacing one slice merges once, play counts / liked / downloaded /
//                BPM facts without a merge, revisions per dependency, depsOf
//   bpm          the store: ids, video, song key, tag over analysis, file stamps, JSON round trip, clearing analyses
//   genre        the Tür field: contains / is / is not / does not contain over a song's genres ("Hip-Hop" == "hip hop"),
//                unknown genres never match, the genre source asked per copy, refreshGenres without a merge, depsOf
//   timing       5 000 and 50 000 songs: prepare, merge, evaluate, memory
//   rules_test
#include "app/BpmStore.h"
#include "app/RuleLists.h"
#include "audio/KeyNotation.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
using namespace st::app::rules;

namespace {

int g_failures = 0;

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
constexpr int64_t kNow = 1'790'000'000;

catalog::Track track(const std::string& id, const std::string& name, const std::string& artist, int durS = 200,
                     int64_t added = 0, const std::string& album = "Album") {
    catalog::Track t;
    t.id = id;
    t.name = name;
    t.artists = {{"a-" + artist, artist}};
    t.album = {"al-" + album, album, {}};
    t.durationMs = durS * 1000;
    t.addedAt = added;
    return t;
}

Slice slice(const std::string& id, Source src, std::vector<Item> items, const std::string& name = {}) {
    Slice s;
    s.id = id;
    s.source = src;
    s.name = name;
    s.items = std::move(items);
    return s;
}

Item item(catalog::Track t, int year = 0) { return {std::move(t), year}; }

Definition def(std::vector<Rule> rules, bool any = false) {
    Definition d;
    d.name = "t";
    if (!rules.empty()) {
        Group g;
        g.any = any;
        g.rules = std::move(rules);
        d.groups.push_back(std::move(g));
    }
    d.any = any;
    d.sort = SortKey::Title;
    d.descending = false;
    return d;
}

Rule rule(Field f, Op o, std::string text = {}, double a = 0, double b = 0) { return {f, o, std::move(text), a, b}; }

Context ctx() { return {kNow, kNow / kDay, "list"}; }

// Keys, tempos and energies for a few of library()'s songs (Run 8A, Sprint 9A, Istanbul 8B, Gülpembe 3B without a tempo).
MusicFacts music(const catalog::Track& t, const std::wstring&) {
    MusicFacts m;
    auto set = [&](float bpm, const char* key, float energy) {
        m.bpm = bpm;
        m.key = st::audio::key::parse(key);
        m.keyConfidence = 0.8f;
        m.energy = energy;
    };
    if (t.name == "Run") set(162, "8A", 0.8f);
    if (t.name == "Sprint") set(174.6f, "9A", 0.9f);
    if (t.name == "Istanbul") set(96, "8B", 0.3f);
    if (t.name == "Gülpembe") set(0, "3B", 0.4f);
    return m;
}

std::vector<std::string> names(Pool& p, const Result& r) {
    std::vector<std::string> out;
    for (uint32_t i : r.songs) out.push_back(p.track(p.songs()[i]).name);
    return out;
}
std::set<std::string> nameSet(Pool& p, const Definition& d) {
    const auto v = names(p, evaluate(d, p, ctx()));
    return {v.begin(), v.end()};
}

// A small library: liked (Spotify), two playlists, local files, downloads and a history.
Pool library() {
    Pool p;
    p.setSlice(slice("liked", Liked,
                     {item(track("spotify:track:1", "Bir", "Tarkan", 245, kNow - 3 * kDay)),
                      item(track("spotify:track:2", "Şımarık", "Tarkan", 230, kNow - 40 * kDay)),
                      item(track("spotify:track:3", "Gülpembe", "Barış Manço", 300, kNow - 400 * kDay))}));
    p.setSlice(slice("playlist:p1", Playlists,
                     {item(track("spotify:track:2", "Şımarık", "Tarkan", 230, kNow - 10 * kDay)),
                      item(track("spotify:track:4", "Run", "Runner", 170, kNow - 5 * kDay)),
                      item(track("spotify:track:5", "Sprint", "Runner", 150, kNow - 5 * kDay))},
                     "Koşu"));
    p.setSlice(slice("playlist:local:p2", Playlists, {item(track("spotify:track:4", "Run", "Runner", 170, kNow - 2 * kDay))}, "Yerel liste"));
    // The same song as liked "Bir" (same title + first artist, other casing): merged, and the file plays.
    p.setSlice(slice("local", LocalFiles,
                     {item(track("local:aa", "BİR", "TARKAN", 246), 1997), item(track("local:bb", "Istanbul", "Nobody", 400), 2021)}));
    p.setSlice(slice("downloads", Downloads, {item(track("spotify:track:5", "Sprint", "Runner", 150, kNow - kDay))}));
    const auto heard = track("aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa", "Old Song", "Someone", 0);   // a MusicBrainz song
    p.setSlice(slice("history", History, {item(track("spotify:track:3", "Gülpembe", "Barış Manço", 300)), item(heard)}));
    return p;
}

// ---- json ------------------------------------------------------------------------------------------------------------

void testJson() {
    std::printf("json\n");
    Definition d;
    d.name = "Koşu 150-175 · ğüşiöç";
    d.any = true;
    Group g1;
    g1.rules = {rule(Field::Bpm, Op::Between, {}, 150, 175), rule(Field::Duration, Op::Greater, {}, 180)};
    Group g2;
    g2.any = true;
    g2.rules = {rule(Field::Artist, Op::IsNot, "Tarkan"), rule(Field::LastPlayed, Op::NotInLast, {}, 90),
                rule(Field::Playlist, Op::NotIn, "spotify:playlist:x"), rule(Field::Catalog, Op::In, "local"),
                rule(Field::Liked, Op::Yes), rule(Field::Year, Op::Unknown), rule(Field::Added, Op::After, {}, 1.7e9)};
    d.groups = {g1, g2};
    d.sort = SortKey::LastPlayed;
    d.descending = false;
    d.limit = Limit::Minutes;
    d.limitValue = 90;
    d.sources = Liked | LocalFiles | History;
    const auto j = toJson(d);
    CHECK(j.value("shadetube.rulelist", 0) == 1);
    const auto back = fromJson(nlohmann::json::parse(j.dump()));
    CHECK(back.has_value() && *back == d);
    // Every field and operator name maps back.
    for (int f = 0; f < static_cast<int>(Field::Count); ++f) CHECK(fieldFromName(fieldName(static_cast<Field>(f))) == static_cast<Field>(f));
    for (int o = 0; o < static_cast<int>(Op::Count); ++o) CHECK(opFromName(opName(static_cast<Op>(o))) == static_cast<Op>(o));
    for (int s = 0; s < static_cast<int>(SortKey::Count); ++s) CHECK(sortFromName(sortName(static_cast<SortKey>(s))) == static_cast<SortKey>(s));

    std::string err;
    CHECK(!fromJson(nlohmann::json::array(), &err) && !err.empty());
    CHECK(!fromJson(nlohmann::json{{"name", "x"}}, &err));                     // not ours
    CHECK(!fromJson(nlohmann::json{{"shadetube.rulelist", 2}}, &err));         // newer
    CHECK(!fromJson(nlohmann::json{{"shadetube.playlist", 1}}, &err));         // a playlist file
    int dropped = 0;
    const auto odd = fromJson(nlohmann::json::parse(R"({"shadetube.rulelist":1,"name":"  x  ","match":"maybe",
        "groups":[{"rules":[{"field":"mood","op":"is","text":"happy"},{"field":"bpm","op":"contains","text":"1"},
                            {"field":"plays","op":"lt","a":"many"},{"field":"title","op":"contains","text":42},
                            {"field":"year","op":"gt","a":1e300}]},"nope",{"rules":"x"}],
        "sort":{"by":"loudness","desc":"yes"},"limit":{"kind":"songs","value":99999999},"sources":["mars"]})"),
                              &err, &dropped);
    CHECK(odd.has_value());
    if (odd) {
        CHECK(odd->name == "x" && !odd->any);
        CHECK(dropped == 2);                                 // the unknown field, bpm "contains"
        CHECK(odd->groups.size() == 1 && odd->groups[0].rules.size() == 3);
        CHECK(odd->groups[0].rules[0].a == 0);               // "many" is no number
        CHECK(odd->groups[0].rules[1].text.empty());         // 42 is no text
        CHECK(odd->sort == SortKey::Added && odd->descending);
        CHECK(odd->limit == Limit::Songs && odd->limitValue == kMaxLimitSongs);
        CHECK(odd->sources == kAllSources);
    }
    // The rule cap.
    nlohmann::json many = toJson(def({}));
    nlohmann::json rules = nlohmann::json::array();
    for (int i = 0; i < 100; ++i) rules.push_back({{"field", "title"}, {"op", "contains"}, {"text", "a"}});
    many["groups"] = nlohmann::json::array({{{"match", "all"}, {"rules", rules}}});
    const auto capped = fromJson(many, nullptr, &dropped);
    CHECK(capped && capped->groups[0].rules.size() == kMaxRules && dropped == 100 - static_cast<int>(kMaxRules));
}

// ---- pool ------------------------------------------------------------------------------------------------------------

void testPool() {
    std::printf("pool\n");
    Pool p = library();
    const auto& songs = p.songs();
    // Bir (liked + local), Şımarık (liked + playlist), Gülpembe (liked + history), Run (two playlists), Sprint
    // (playlist + download), Istanbul, Old Song.
    CHECK(songs.size() == 7);
    CHECK(p.merges() == 1);
    auto find = [&](const std::string& name) -> const Song* {
        for (const auto& s : songs)
            if (rules::fold(p.track(s).name) == rules::fold(name)) return &s;
        return nullptr;
    };
    const Song* bir = find("Bir");
    CHECK(bir && p.track(*bir).id == "local:aa");                     // the local file plays
    CHECK(bir && bir->local && bir->year == 1997 && (bir->sources & Liked) && (bir->sources & LocalFiles));
    CHECK(bir && bir->liked && bir->likedAt == kNow - 3 * kDay && bir->added == kNow - 3 * kDay);
    const Song* sim = find("Şımarık");
    CHECK(sim && sim->added == kNow - 40 * kDay && sim->playlists.size() == 1);   // the earliest addedAt
    const Song* run = find("Run");
    CHECK(run && run->playlists.size() == 2 && !run->liked);
    const Song* sprint = find("Sprint");
    CHECK(sprint && sprint->downloaded && p.track(*sprint).id == "spotify:track:5");
    const Song* old = find("Old Song");
    CHECK(old && old->sources == History && old->added == 0);
    CHECK(p.playlists().size() == 2 && p.playlistIndex("p1") >= 0 && p.playlistIndex("local:p2") >= 0 && p.playlistIndex("x") == -1);
    CHECK(p.playlists()[static_cast<size_t>(p.playlistIndex("p1"))].name == "Koşu");
    // Catalog of ids.
    CHECK(catalogOf("spotify:track:1") == Catalog::Spotify && catalogOf("yt:abc") == Catalog::YouTube &&
          catalogOf("local:1") == Catalog::Local && catalogOf("aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa") == Catalog::MusicBrainz &&
          catalogOf("import:1") == Catalog::Other);
    CHECK(songKey(track("x", "Ağlama", "Barış")) == rules::fold("Ağlama") + L'\x1f' + rules::fold("Barış"));
    CHECK(songKey(catalog::Track{}) == L"id:");
}

// ---- rules -----------------------------------------------------------------------------------------------------------

void testRules() {
    std::printf("rules\n");
    Pool p = library();
    std::unordered_map<std::wstring, PlayStats> stats;
    stats[songKey(track("", "Bir", "Tarkan"))] = {60, 2, kNow - 300 * kDay, kNow - 100 * kDay};
    stats[songKey(track("", "Run", "Runner"))] = {12, 9, kNow - 20 * kDay, kNow - kDay};
    stats[songKey(track("", "Gülpembe", "Barış Manço"))] = {3, 0, kNow - 500 * kDay, kNow - 200 * kDay};
    p.setStats(stats);
    p.setLiked({"spotify:track:1", "spotify:track:2", "spotify:track:3", "spotify:track:5"});
    p.setBpm([](const catalog::Track& t, const std::wstring&) -> float {
        if (t.name == "Run") return 162;
        if (t.name == "Sprint") return 174.6f;
        if (t.name == "Istanbul") return 96;
        return 0;
    });
    using S = std::set<std::string>;
    // Text: accent / case / Turkish dotted I insensitive; several artists.
    CHECK(nameSet(p, def({rule(Field::Title, Op::Contains, "simar")})) == S{"Şımarık"});
    CHECK(nameSet(p, def({rule(Field::Title, Op::Is, "bir")})) == S{"BİR"});
    CHECK(nameSet(p, def({rule(Field::Title, Op::StartsWith, "is")})) == S{"Istanbul"});
    CHECK(nameSet(p, def({rule(Field::Artist, Op::Is, "barış manço")})) == S{"Gülpembe"});
    CHECK(nameSet(p, def({rule(Field::Artist, Op::IsNot, "Tarkan"), rule(Field::Artist, Op::NotContains, "runner")})) ==
          (S{"Gülpembe", "Istanbul", "Old Song"}));
    CHECK(nameSet(p, def({rule(Field::Album, Op::NotContains, "album")})).empty());
    // Numbers, unknown values.
    CHECK(nameSet(p, def({rule(Field::Year, Op::Greater, {}, 2020)})) == S{"Istanbul"});
    CHECK(nameSet(p, def({rule(Field::Year, Op::Between, {}, 2000, 1990)})) == S{"BİR"});   // ends in any order
    CHECK(nameSet(p, def({rule(Field::Year, Op::Unknown)})).size() == 5);
    CHECK(nameSet(p, def({rule(Field::Year, Op::Less, {}, 3000)})).size() == 2);            // unknown never matches
    CHECK(nameSet(p, def({rule(Field::Plays, Op::Less, {}, 50)})).size() == 6);             // 0 plays count as plays
    CHECK(nameSet(p, def({rule(Field::Plays, Op::Greater, {}, 50)})) == S{"BİR"});
    CHECK(nameSet(p, def({rule(Field::Skips, Op::Greater, {}, 5)})) == S{"Run"});
    CHECK(nameSet(p, def({rule(Field::Duration, Op::Greater, {}, 180)})) == (S{"BİR", "Şımarık", "Gülpembe", "Istanbul"}));
    CHECK(nameSet(p, def({rule(Field::Duration, Op::Less, {}, 160)})) == S{"Sprint"});      // Old Song: unknown length
    CHECK(nameSet(p, def({rule(Field::Bpm, Op::Between, {}, 150, 175)})) == (S{"Run", "Sprint"}));
    CHECK(nameSet(p, def({rule(Field::Bpm, Op::Equals, {}, 175)})) == S{"Sprint"});        // 174.6 rounds to 175
    CHECK(nameSet(p, def({rule(Field::Bpm, Op::Known)})).size() == 3);
    // Dates.
    CHECK(nameSet(p, def({rule(Field::Added, Op::InLast, {}, 7)})) == (S{"BİR", "Run", "Sprint"}));
    CHECK(nameSet(p, def({rule(Field::Added, Op::NotInLast, {}, 30)})) == (S{"Şımarık", "Gülpembe"}));   // unknown: no
    CHECK(nameSet(p, def({rule(Field::LastPlayed, Op::NotInLast, {}, 90)})) == (S{"BİR", "Şımarık", "Gülpembe", "Sprint", "Istanbul", "Old Song"}));
    CHECK(nameSet(p, def({rule(Field::LastPlayed, Op::Never)})).size() == 4);
    CHECK(nameSet(p, def({rule(Field::FirstPlayed, Op::InLast, {}, 30)})) == S{"Run"});
    CHECK(nameSet(p, def({rule(Field::LikedAt, Op::Before, {}, static_cast<double>(kNow - 30 * kDay))})) == (S{"Şımarık", "Gülpembe"}));
    CHECK(nameSet(p, def({rule(Field::Added, Op::After, {}, static_cast<double>(kNow - 5 * kDay))})) == (S{"BİR", "Run", "Sprint"}));
    // Booleans, sets.
    CHECK(nameSet(p, def({rule(Field::Liked, Op::Yes)})) == (S{"BİR", "Şımarık", "Gülpembe", "Sprint"}));
    CHECK(nameSet(p, def({rule(Field::Liked, Op::No)})) == (S{"Run", "Istanbul", "Old Song"}));
    CHECK(nameSet(p, def({rule(Field::Downloaded, Op::Yes)})) == S{"Sprint"});
    CHECK(nameSet(p, def({rule(Field::LocalFile, Op::Yes)})) == (S{"BİR", "Istanbul"}));
    CHECK(nameSet(p, def({rule(Field::Playlist, Op::In, "p1")})) == (S{"Şımarık", "Run", "Sprint"}));
    CHECK(nameSet(p, def({rule(Field::Playlist, Op::NotIn, "p1"), rule(Field::Playlist, Op::NotIn, "local:p2")})).size() == 4);
    CHECK(nameSet(p, def({rule(Field::Playlist, Op::In, "gone")})).empty());
    CHECK(nameSet(p, def({rule(Field::Catalog, Op::In, "musicbrainz")})) == S{"Old Song"});
    CHECK(nameSet(p, def({rule(Field::Catalog, Op::In, "local")})) == (S{"BİR", "Istanbul"}));
    // All / any, groups, unfinished rows, sources.
    CHECK(nameSet(p, def({rule(Field::Liked, Op::Yes), rule(Field::Bpm, Op::Greater, {}, 100)})) == S{"Sprint"});
    CHECK(nameSet(p, def({rule(Field::Liked, Op::Yes), rule(Field::Bpm, Op::Greater, {}, 100)}, true)).size() == 5);
    {
        Definition d = def({rule(Field::Liked, Op::Yes)});
        Group g;
        g.any = true;
        g.rules = {rule(Field::Artist, Op::Is, "Tarkan"), rule(Field::Downloaded, Op::Yes)};
        d.groups.push_back(g);
        CHECK(nameSet(p, d) == (S{"BİR", "Şımarık", "Sprint"}));
        d.any = true;
        CHECK(nameSet(p, d).size() == 4);
    }
    CHECK(nameSet(p, def({rule(Field::Title, Op::Contains, "  ")})).size() == 7);   // no value yet: ignored
    CHECK(!valid(rule(Field::Bpm, Op::Contains)) && valid(rule(Field::Bpm, Op::Unknown)) && !valid(rule(Field::Catalog, Op::In, "mars")));
    {   // The musical key ("Ton"): is, compatible (Camelot neighbours: the same number ±1, the other letter), known.
        Pool q = library();
        q.setMusic(music);
        CHECK(nameSet(q, def({rule(Field::Key, Op::Is, "Am")})) == S{"Run"});
        CHECK(nameSet(q, def({rule(Field::Key, Op::Is, "8A")})) == S{"Run"});
        CHECK(nameSet(q, def({rule(Field::Key, Op::Compatible, "8A")})) == (S{"Run", "Sprint", "Istanbul"}));
        CHECK(nameSet(q, def({rule(Field::Key, Op::Compatible, "Db")})) == S{"Gülpembe"});
        CHECK(nameSet(q, def({rule(Field::Key, Op::Known)})).size() == 4 && nameSet(q, def({rule(Field::Key, Op::Unknown)})).size() == 3);
        CHECK(nameSet(q, def({rule(Field::Bpm, Op::Known)})).size() == 3);   // setMusic carries the tempo too
        CHECK(!valid(rule(Field::Key, Op::Is, "H#")) && !valid(rule(Field::Key, Op::Is)) && valid(rule(Field::Key, Op::Is, "8A")) &&
              valid(rule(Field::Key, Op::Unknown)) && !valid(rule(Field::Key, Op::Contains, "Am")));
        CHECK((depsOf(def({rule(Field::Key, Op::Known)})) & DepBpm) != 0);
        Definition kd = def({rule(Field::Key, Op::Compatible, "Am")});
        kd.sort = SortKey::Flow;
        const auto back = fromJson(toJson(kd));
        CHECK(back && *back == kd && toJson(kd).dump().find("\"compatible\"") != std::string::npos);
    }
    {
        Definition d = def({});
        d.sources = LocalFiles;
        CHECK(nameSet(p, d) == (S{"BİR", "Istanbul"}));
        d.sources = History;
        CHECK(nameSet(p, d) == (S{"Gülpembe", "Old Song"}));
    }
}

// ---- order -----------------------------------------------------------------------------------------------------------

void testOrder() {
    std::printf("order\n");
    Pool p = library();
    p.setStats({{songKey(track("", "Run", "Runner")), {12, 0, kNow - 20 * kDay, kNow - kDay}},
                {songKey(track("", "Bir", "Tarkan")), {60, 0, kNow - 30 * kDay, kNow - 5 * kDay}}});
    p.setBpm([](const catalog::Track& t, const std::wstring&) -> float { return t.name == "Run" ? 162.f : t.name == "Istanbul" ? 96.f : 0.f; });
    Definition d = def({});
    d.sort = SortKey::Plays;
    d.descending = true;
    auto r = names(p, evaluate(d, p, ctx()));
    CHECK(r.size() == 7 && r[0] == "BİR" && r[1] == "Run");
    d.sort = SortKey::LastPlayed;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r[0] == "Run" && r[1] == "BİR");
    d.descending = false;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r[0] == "BİR" && r[1] == "Run");   // never played stays last either way
    d.sort = SortKey::Bpm;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r[0] == "Istanbul" && r[1] == "Run");
    d.descending = true;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r[0] == "Run" && r[1] == "Istanbul");
    d.sort = SortKey::Title;
    d.descending = false;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r.front() == "BİR" && r.back() == "Sprint");   // "bir" < "gulpembe" < ... < "simarik" < "sprint"
    d.sort = SortKey::Year;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r[0] == "BİR" && r[1] == "Istanbul");
    d.sort = SortKey::Duration;
    d.descending = true;
    r = names(p, evaluate(d, p, ctx()));
    CHECK(r[0] == "Istanbul" && r.back() == "Old Song");   // unknown length last
    // Random: the same order all day, another the next day, the same for a song whatever else is there.
    d.sort = SortKey::Random;
    Context c = ctx();
    const auto a = names(p, evaluate(d, p, c));
    CHECK(a == names(p, evaluate(d, p, c)));
    bool differs = false;
    for (int k = 1; k <= 5 && !differs; ++k) {
        Context next = c;
        next.day += k;
        differs = names(p, evaluate(d, p, next)) != a;
    }
    CHECK(differs);
    {
        Definition onlyLocal = d;
        onlyLocal.sources = LocalFiles;
        const auto sub = names(p, evaluate(onlyLocal, p, c));
        std::vector<std::string> filtered;
        for (const auto& n : a)
            if (n == "BİR" || n == "Istanbul") filtered.push_back(n);
        CHECK(sub == filtered);
    }
    // The key (Camelot order, unknown last) and the flow order (deterministic; unknown last; a limit keeps the newest).
    {
        Pool q = library();
        q.setMusic(music);
        Definition k = def({});
        k.sort = SortKey::Key;
        k.descending = false;
        auto kr = names(q, evaluate(k, q, ctx()));
        CHECK(kr.size() == 7 && kr[0] == "Gülpembe" && kr[1] == "Run" && kr[2] == "Istanbul" && kr[3] == "Sprint");
        k.descending = true;
        kr = names(q, evaluate(k, q, ctx()));
        CHECK(kr[0] == "Sprint" && kr[3] == "Gülpembe");
        k.sort = SortKey::Flow;
        const auto f1 = names(q, evaluate(k, q, ctx()));
        CHECK(f1.size() == 7 && f1 == names(q, evaluate(k, q, ctx())));
        CHECK(std::set<std::string>(f1.begin(), f1.begin() + 4) == (std::set<std::string>{"Run", "Sprint", "Istanbul", "Gülpembe"}));
        k.limit = Limit::Songs;
        k.limitValue = 3;   // the newest three: BİR (3 days), Run and Sprint (5 days); BİR knows nothing: last
        const auto f2 = names(q, evaluate(k, q, ctx()));
        CHECK(f2.size() == 3 && f2[2] == "BİR" && std::set<std::string>(f2.begin(), f2.begin() + 2) == (std::set<std::string>{"Run", "Sprint"}));
    }
    // Limits.
    d.sort = SortKey::Title;
    d.descending = false;
    d.limit = Limit::Songs;
    d.limitValue = 3;
    const auto lim = evaluate(d, p, ctx());
    CHECK(lim.songs.size() == 3 && lim.matched == 7);
    d.limit = Limit::Minutes;
    d.limitValue = 10;   // 600 s: Bir 246 + Gülpembe 300 = 546, + Istanbul 400 too much
    const auto mins = evaluate(d, p, ctx());
    CHECK(mins.songs.size() == 2 && mins.totalMs == 546'000);
    d.limit = Limit::None;
    const auto all = evaluate(d, p, ctx());
    CHECK(all.totalMs == (246 + 230 + 300 + 170 + 150 + 400) * 1000 + kAssumedMs);
}

// ---- incremental -----------------------------------------------------------------------------------------------------

void testIncremental() {
    std::printf("incremental\n");
    Pool p = library();
    (void)p.songs();
    const size_t m0 = p.merges();
    const uint64_t songs0 = p.revision(DepSongs);
    // The same slice again: nothing happens.
    CHECK(!p.setSlice(slice("downloads", Downloads, {item(track("spotify:track:5", "Sprint", "Runner", 150, kNow - kDay))})));
    (void)p.songs();
    CHECK(p.merges() == m0 && p.revision(DepSongs) == songs0);
    // One slice replaced: one merge.
    CHECK(p.setSlice(slice("downloads", Downloads,
                           {item(track("spotify:track:5", "Sprint", "Runner", 150, kNow - kDay)),
                            item(track("spotify:track:9", "Fresh", "New", 210, kNow))})));
    CHECK(p.songs().size() == 8 && p.merges() == m0 + 1 && p.revision(DepSongs) == songs0 + 1);
    CHECK(p.removeSlice("history") && p.songs().size() == 7);   // Old Song goes, Gülpembe stays (liked)
    CHECK(!p.removeSlice("history"));
    // Facts: no merge.
    const size_t m1 = p.merges();
    const uint64_t plays0 = p.revision(DepPlays);
    const Definition heavy = def({rule(Field::Plays, Op::Greater, {}, 10)});
    CHECK(evaluate(heavy, p, ctx()).songs.empty());
    p.updateStats({{songKey(track("", "Run", "Runner")), {11, 0, kNow - kDay, kNow}}});
    CHECK(p.merges() == m1 && p.revision(DepPlays) == plays0 + 1);
    CHECK(names(p, evaluate(heavy, p, ctx())) == std::vector<std::string>{"Run"});
    p.updateStats({{songKey(track("", "Run", "Runner")), {9, 0, kNow - kDay, kNow}}});
    CHECK(evaluate(heavy, p, ctx()).songs.empty());
    const uint64_t liked0 = p.revision(DepLiked);
    p.setLiked({"spotify:track:4"});
    CHECK(p.revision(DepLiked) == liked0 + 1 && p.merges() == m1);
    CHECK(nameSet(p, def({rule(Field::Liked, Op::Yes)})).count("Run") == 1);
    p.setLiked({"spotify:track:4"});   // the same set: no change
    CHECK(p.revision(DepLiked) == liked0 + 1);
    const uint64_t dl0 = p.revision(DepDownloads);
    p.setDownloaded({"spotify:track:1"});
    CHECK(p.revision(DepDownloads) == dl0 + 1 && nameSet(p, def({rule(Field::Downloaded, Op::Yes)})).count("BİR") == 1);
    float bpm = 0;
    p.setBpm([&bpm](const catalog::Track& t, const std::wstring&) { return t.name == "Fresh" ? bpm : 0.f; });
    const Definition fast = def({rule(Field::Bpm, Op::Greater, {}, 120)});
    CHECK(evaluate(fast, p, ctx()).songs.empty());
    bpm = 128;
    const uint64_t b0 = p.revision(DepBpm);
    p.refreshBpm();
    CHECK(p.revision(DepBpm) == b0 + 1 && names(p, evaluate(fast, p, ctx())) == std::vector<std::string>{"Fresh"});
    CHECK(p.merges() == m1);
    // Stats set before the merge apply at the merge.
    Pool q;
    q.setStats({{songKey(track("", "Bir", "Tarkan")), {5, 1, kNow - kDay, kNow}}});
    q.setSlice(slice("liked", Liked, {item(track("spotify:track:1", "Bir", "Tarkan"))}));
    CHECK(q.songs().size() == 1 && q.songs()[0].stats.plays == 5);
    // Dependencies.
    CHECK(depsOf(def({})) == DepSongs);
    CHECK(depsOf(def({rule(Field::Plays, Op::Less, {}, 3)})) == (DepSongs | DepPlays));
    CHECK(depsOf(def({rule(Field::Added, Op::InLast, {}, 3)})) == (DepSongs | DepDay));
    CHECK(depsOf(def({rule(Field::Added, Op::After, {}, 3)})) == DepSongs);
    CHECK(depsOf(def({rule(Field::Bpm, Op::Known), rule(Field::Liked, Op::Yes), rule(Field::Downloaded, Op::No)})) ==
          (DepSongs | DepBpm | DepLiked | DepDownloads));
    Definition rnd = def({});
    rnd.sort = SortKey::Random;
    CHECK(depsOf(rnd) == (DepSongs | DepDay));
    rnd.sort = SortKey::LastPlayed;
    CHECK(depsOf(rnd) == (DepSongs | DepPlays));
}

// ---- genre -----------------------------------------------------------------------------------------------------------

void testGenre() {
    std::printf("genre\n");
    using S = std::set<std::string>;
    CHECK(genreFold("  Hip-Hop_ ") == L"hip hop" && genreFold("R&B") == L"r&b" && genreFold("Drum  and   Bass") == L"drum and bass");
    CHECK(opsFor(Field::Genre).size() == 4 && !valid(rule(Field::Genre, Op::StartsWith, "x")) && !valid(rule(Field::Genre, Op::Is, " ")));
    Pool p = library();
    int asked = 0;
    // As GenreLookup answers: a local file by its tag, the others by their first artist; "Old Song" is unknown.
    p.setGenres([&asked](const catalog::Track& t) -> std::vector<std::string> {
        ++asked;
        if (t.id == "local:bb") return {"Electronic"};
        const std::string a = t.artists.empty() ? std::string() : t.artists[0].name;
        if (a == "Tarkan" || a == "TARKAN") return {"Pop", "Turkish Pop"};
        if (a == "Runner") return {"Hip-Hop"};
        if (a == "Barış Manço") return {"Anadolu Rock", "Rock"};
        return {};
    });
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Contains, "rock")})) == S{"Gülpembe"});
    CHECK(asked > 0);   // asked at the merge (setGenres before it only stores the source)
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Is, "hip hop")})) == (S{"Run", "Sprint"}));
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Is, "HIP-HOP")})) == (S{"Run", "Sprint"}));
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Is, "pop")})) == (S{"BİR", "Şımarık"}));
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Is, "turkish  pop")})) == (S{"BİR", "Şımarık"}));
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Is, "rock")})) == S{"Gülpembe"});
    // "is not" / "does not contain": songs whose genres are known and none matches (Old Song's are not known).
    CHECK(nameSet(p, def({rule(Field::Genre, Op::IsNot, "pop")})) == (S{"Gülpembe", "Run", "Sprint", "Istanbul"}));
    CHECK(nameSet(p, def({rule(Field::Genre, Op::NotContains, "rock")})) == (S{"BİR", "Şımarık", "Run", "Sprint", "Istanbul"}));
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Contains, "jazz")})).empty());
    // Combined with other fields.
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Contains, "pop"), rule(Field::Title, Op::Contains, "bir")})) == S{"BİR"});   // the file plays
    // A new genre source: the revision moves without a merge, the answer changes.
    const uint64_t m = p.merges(), g0 = p.revision(DepGenre);
    p.setGenres([](const catalog::Track& t) -> std::vector<std::string> {
        return t.name == "Old Song" ? std::vector<std::string>{"Jazz"} : std::vector<std::string>{};
    });
    CHECK(p.revision(DepGenre) == g0 + 1 && p.merges() == m);
    CHECK(nameSet(p, def({rule(Field::Genre, Op::Contains, "jazz")})) == S{"Old Song"});
    CHECK(depsOf(def({rule(Field::Genre, Op::Is, "pop")})) == (DepSongs | DepGenre));
    // JSON: the field keeps its name.
    CHECK(std::string(fieldName(Field::Genre)) == "genre" && fieldFromName("genre") == Field::Genre);
}

// ---- bpm store -------------------------------------------------------------------------------------------------------

void testBpmStore() {
    std::printf("bpm\n");
    bpm::Store s;
    const std::wstring key = songKey(track("", "Run", "Runner"));
    CHECK(s.put({162.4f, bpm::Source::Analysis, 0.6f, kNow, bpm::stampOf(1000, 5), {"local:aa"}, key}));
    CHECK(!s.put({162.4f, bpm::Source::Analysis, 0.6f, kNow, bpm::stampOf(1000, 5), {"local:aa"}, key}));   // nothing new
    CHECK(s.of("local:aa", "", L"") == 162.4f);
    CHECK(s.of("spotify:track:4", "", key) == 162.4f);   // the same song from another source
    CHECK(s.of("spotify:track:4", "", L"") == 0);
    CHECK(s.current("local:aa", bpm::stampOf(1000, 5)) && !s.current("local:aa", bpm::stampOf(1000, 6)) && !s.current("x", 0));
    // A cached stream: its video and the catalog ids it played for.
    CHECK(s.put({128, bpm::Source::Analysis, 0.7f, kNow, 0, {"yt:vid", "spotify:track:9"}, {}}));
    CHECK(s.of("other", "vid", L"") == 128 && s.of("spotify:track:9", "", L"") == 128);
    // A tag beats an analysis; the analysis doesn't take the tagged id back.
    CHECK(s.put({170, bpm::Source::Tag, 1, kNow, bpm::stampOf(1000, 7), {"local:aa"}, key}));
    CHECK(s.of("local:aa", "", L"") == 170 && s.byId("local:aa")->source == bpm::Source::Tag);
    CHECK(!s.put({150, bpm::Source::Analysis, 0.5f, kNow, 0, {"local:aa"}, key}));
    CHECK(s.of("local:aa", "", L"") == 170 && s.of("", "", key) == 170);
    // No beat: kept (not analysed again), but no tempo.
    CHECK(s.put({0, bpm::Source::Analysis, 0.02f, kNow, bpm::stampOf(9, 9), {"local:cc"}, {}}));
    CHECK(s.current("local:cc", bpm::stampOf(9, 9)) && s.of("local:cc", "", L"") == 0);
    CHECK(s.size() == 4 && s.known() == 3);
    // JSON round trip.
    const auto back = bpm::Store::fromJson(nlohmann::json::parse(s.toJson().dump()));
    CHECK(back.size() == s.size() && back.of("local:aa", "", L"") == 170 && back.of("other", "vid", L"") == 128 &&
          back.of("", "", key) == 170 && back.current("local:aa", bpm::stampOf(1000, 7)) && back.current("local:cc", bpm::stampOf(9, 9)));
    CHECK(bpm::Store::fromJson(nlohmann::json::array()).size() == 0);
    CHECK(bpm::Store::fromJson(nlohmann::json::parse(R"({"v":1,"e":[{"b":"x","i":[1,"ok"]},{"b":1e9,"i":["big"]}]})")).of("big", "", L"") == 999);
    // Forgetting the analyses keeps the tags.
    bpm::Store c = s;
    c.clearAnalysis();
    CHECK(c.of("local:aa", "", L"") == 170 && c.of("other", "vid", L"") == 0 && !c.current("local:cc", 0));
    CHECK(bpm::label(127.6f) == L"128" && bpm::label(0).empty());
    // A removed tag: the ids are forgotten (the file is looked at again), the song key stays with its entry.
    bpm::Store f = s;
    CHECK(f.forget({"local:aa"}) && !f.current("local:aa", 0) && f.of("local:aa", "", L"") == 0 && !f.forget({"local:aa"}));
    CHECK(f.put({150, bpm::Source::Analysis, 0.5f, kNow, 0, {"local:aa"}, {}}) && f.of("local:aa", "", L"") == 150);
    // The musical key and the energy next to the tempo.
    {
        bpm::Store k;
        bpm::Entry a{120, bpm::Source::Analysis, 0.6f, kNow, bpm::stampOf(5, 5), {"local:k"}, {}};
        a.musicalKey = 21;   // A minor
        a.keyFrom = bpm::KeyFrom::Analysis;
        a.keyConfidence = 0.8f;
        a.energy = 0.4f;
        CHECK(k.put(a) && !k.put(a));
        auto m = k.music("local:k", "", L"");
        CHECK(m.bpm == 120 && m.key == 21 && std::abs(m.keyConfidence - 0.8f) < 1e-6f && std::abs(m.energy - 0.4f) < 1e-6f && m.keyLooked);
        CHECK(k.keyCurrent("local:k", bpm::stampOf(5, 5)) && !k.keyCurrent("local:k", bpm::stampOf(5, 6)));
        // An entry of 0.12 (no key looked at): current for its tempo, not for its key.
        CHECK(k.put({100, bpm::Source::Analysis, 0.5f, kNow, 0, {"local:old"}, {}}));
        CHECK(k.current("local:old", 0) && !k.keyCurrent("local:old", 0) && !k.music("local:old", "", L"").keyLooked);
        // Analysed, no key found: looked at, none.
        bpm::Entry n{90, bpm::Source::Analysis, 0.5f, kNow, 0, {"local:none"}, {}};
        n.keyFrom = bpm::KeyFrom::Analysis;
        CHECK(k.put(n) && k.keyCurrent("local:none", 0) && k.music("local:none", "", L"").key == -1 && k.music("local:none", "", L"").keyLooked);
        // The same file's tempo again without a key keeps its key.
        CHECK(!k.put({120, bpm::Source::Analysis, 0.6f, kNow, bpm::stampOf(5, 5), {"local:k"}, {}}) && k.music("local:k", "", L"").key == 21);
        // A tempo tag holds its id; a later analysis' key and energy land on it.
        CHECK(k.put({170, bpm::Source::Tag, 1, kNow, bpm::stampOf(7, 7), {"local:t"}, {}}));
        bpm::Entry an{150, bpm::Source::Analysis, 0.5f, kNow, bpm::stampOf(7, 7), {"local:t"}, {}};
        an.musicalKey = 3;
        an.keyFrom = bpm::KeyFrom::Analysis;
        an.keyConfidence = 0.7f;
        an.energy = 0.7f;
        CHECK(k.put(an));
        m = k.music("local:t", "", L"");
        CHECK(m.bpm == 170 && m.key == 3 && std::abs(m.energy - 0.7f) < 1e-6f && k.keyCurrent("local:t", bpm::stampOf(7, 7)));
        // A key tag beats the analysis' key; the analysis' energy still lands.
        CHECK(k.putKey({"local:t"}, 5, bpm::KeyFrom::Tag, 0, -1) && k.music("local:t", "", L"").key == 5);
        CHECK(k.putKey({"local:t"}, 7, bpm::KeyFrom::Analysis, 0.9f, 0.2f) && k.music("local:t", "", L"").key == 5 &&
              std::abs(k.music("local:t", "", L"").energy - 0.2f) < 1e-6f && k.music("local:t", "", L"").keyConfidence == 1);
        CHECK(!k.putKey({"local:t"}, 7, bpm::KeyFrom::Analysis, 0.9f, 0.2f) && !k.putKey({"nobody"}, 1, bpm::KeyFrom::Tag, 1, -1));
        CHECK(k.knownKeys() == 2);
        // JSON round trip: key, source, confidence, energy; "y": "" = looked at, none.
        const auto kb = bpm::Store::fromJson(nlohmann::json::parse(k.toJson().dump()));
        CHECK(kb.music("local:k", "", L"").key == 21 && std::abs(kb.music("local:k", "", L"").keyConfidence - 0.8f) < 0.006f &&
              std::abs(kb.music("local:k", "", L"").energy - 0.4f) < 0.006f && kb.byId("local:t")->keyFrom == bpm::KeyFrom::Tag &&
              kb.music("local:t", "", L"").key == 5 && kb.keyCurrent("local:none", 0) && !kb.keyCurrent("local:old", 0));
        CHECK(bpm::Store::fromJson(nlohmann::json::parse(R"({"v":1,"e":[{"b":128,"i":["x"],"y":"8A","ys":"t"}]})")).music("x", "", L"").key == 21);
        // Forgetting the analyses keeps the tag's key.
        bpm::Store kc = k;
        kc.clearAnalysis();
        CHECK(kc.music("local:t", "", L"").key == 5 && kc.music("local:t", "", L"").energy < 0 && kc.music("local:k", "", L"").key == -1);
        CHECK(bpm::keyLabel(21, true) == L"8A" && bpm::keyLabel(21, false) == L"A min" && bpm::keyLabel(-1, true).empty());
        // A rewritten file (same audio): current under its new stamp; a removed key tag: looked at again.
        CHECK(k.restamp({"local:k"}, bpm::stampOf(5, 9)) && k.keyCurrent("local:k", bpm::stampOf(5, 9)) && !k.restamp({"local:k"}, bpm::stampOf(5, 9)));
        CHECK(k.forgetKey({"local:t"}) && !k.keyCurrent("local:t", 0) && k.current("local:t", 0) && k.music("local:t", "", L"").bpm == 170);
    }
    // A file on disk.
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::filesystem::path file = std::filesystem::path(tmp) / (L"rules-test-bpm-" + std::to_wstring(GetCurrentProcessId()) + L".json");
    CHECK(bpm::Store::save(s.toJson(), file));
    CHECK(bpm::Store::load(file).of("local:aa", "", L"") == 170);
    std::filesystem::remove(file);
    CHECK(bpm::Store::load(file).size() == 0);
}

// ---- timing ----------------------------------------------------------------------------------------------------------

void testTiming(int n) {
    std::printf("timing: %d songs\n", n);
    using clock = std::chrono::steady_clock;
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    // Half of them liked / in playlists, a third local files, all in the history.
    std::vector<Item> liked, local, hist;
    std::vector<std::vector<Item>> playlists(20);
    for (int i = 0; i < n; ++i) {
        auto t = track("spotify:track:" + std::to_string(i), "Şarkı " + std::to_string(i), "Sanatçı " + std::to_string(i % 400),
                       120 + i % 300, kNow - (i % 1000) * kDay, "Albüm " + std::to_string(i % 900));
        if (i % 2 == 0) liked.push_back(item(t));
        playlists[static_cast<size_t>(i % 20)].push_back(item(t));
        if (i % 3 == 0) {
            auto l = t;
            l.id = "local:" + std::to_string(i);
            local.push_back(item(l, 1960 + i % 66));
        }
        hist.push_back(item(t));
    }
    const auto t0 = clock::now();
    std::vector<PreparedSlice> prepared;
    prepared.push_back(prepare(slice("liked", Liked, liked)));
    for (size_t k = 0; k < playlists.size(); ++k)
        prepared.push_back(prepare(slice("playlist:" + std::to_string(k), Playlists, playlists[k], "Liste " + std::to_string(k))));
    prepared.push_back(prepare(slice("local", LocalFiles, local)));
    prepared.push_back(prepare(slice("history", History, hist)));
    const auto t1 = clock::now();
    Pool p;
    for (auto& s : prepared) p.setSlice(std::move(s));
    (void)p.songs();
    const auto t2 = clock::now();
    std::unordered_map<std::wstring, PlayStats> stats;
    for (int i = 0; i < n; i += 2) stats[songKey(track("", "Şarkı " + std::to_string(i), "Sanatçı " + std::to_string(i % 400)))] = {i % 90, i % 7, kNow - 400 * kDay, kNow - (i % 200) * kDay};
    p.setStats(std::move(stats));
    p.setBpm([](const catalog::Track& t, const std::wstring&) { return static_cast<float>(60 + t.durationMs / 1000 % 140); });
    const auto t3 = clock::now();
    Definition d = def({rule(Field::Plays, Op::Less, {}, 50), rule(Field::Duration, Op::Greater, {}, 180),
                        rule(Field::Artist, Op::IsNot, "Sanatçı 7"), rule(Field::Bpm, Op::Between, {}, 150, 175)});
    d.sort = SortKey::LastPlayed;
    d.descending = true;
    d.limit = Limit::Songs;
    d.limitValue = 100;
    const auto r1 = evaluate(d, p, ctx());
    const auto t4 = clock::now();
    const auto r2 = evaluate(def({rule(Field::Title, Op::Contains, "arki 12")}), p, ctx());
    const auto t5 = clock::now();
    Definition rnd = def({});
    rnd.sort = SortKey::Random;
    const auto r3 = evaluate(rnd, p, ctx());
    const auto t6 = clock::now();
    std::printf("  prepare %.1f ms, merge %.1f ms (%zu songs), facts %.1f ms, evaluate: 4 rules + sort + limit %.1f ms (%zu matched), "
                "contains %.1f ms (%zu), all random %.1f ms (%zu); %zu distinct tracks, pool ~%.1f MB\n",
                ms(t0, t1), ms(t1, t2), p.songs().size(), ms(t2, t3), ms(t3, t4), r1.matched, ms(t4, t5), r2.matched, ms(t5, t6),
                r3.matched, p.trackCount(), p.memoryBytes() / 1048576.0);
    CHECK(p.songs().size() == static_cast<size_t>(n));
    CHECK(r1.songs.size() <= 100 && r1.matched > 0);
    CHECK(r3.matched == static_cast<size_t>(n));
    CHECK(ms(t3, t4) < (n <= 5000 ? 250 : 2500));   // Debug build
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    auto run = [&](const char* name) { return only.empty() || only == name; };
    if (run("json")) testJson();
    if (run("pool")) testPool();
    if (run("rules")) testRules();
    if (run("order")) testOrder();
    if (run("incremental")) testIncremental();
    if (run("bpm")) testBpmStore();
    if (run("genre")) testGenre();
    if (run("timing")) {
        testTiming(5000);
        testTiming(50000);
    }
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall rule list checks passed\n");
    return 0;
}
