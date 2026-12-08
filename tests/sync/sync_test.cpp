// sync_test: checks for app/SyncRules (download sync: "Çevrimdışı kullanılabilir").
//
//   store     : sync.json round trip (rules, status, attempts), tolerant parsing (unknown / broken entries,
//               duplicates, error codes), a missing file = no rules (an old profile), a damaged file -> .corrupt +
//               empty, a file cut short -> the previous save
//   retired   : rules of Spotify collections (spotify:*) an older version saved: read into State::retired, never saved
//               back
//   filter    : downloadable (radio stations, local files, podcast episodes, unplayable), ruleTrackIds (order, once)
//   plan      : done / queued / downloading skipped (by anyone), blocked skipped, the retry policy for failed downloads
//               (1 h, 6 h, then given up), duplicates across one listing, the storage cap (estimates, used bytes)
//   drop      : wanted ids across rules, sync downloads no rule wants (queued -> cancel, downloaded -> removed only
//               when asked), the user's own downloads never, a suspicious empty listing
//   progress  : done / active / failed counts of a rule
//   schedule  : ruleDue (never listed, backoff, change debounce, pending relist, periodic intervals per kind, clock
//               going back), backoff steps
//   exclude   : songs taken out of a rule (once, left out of listings / plans / progress, round trip, an old file,
//               tolerant parsing), letting them back in
//
// Runs in a temp folder: the user's profile is never touched.
#include "app/SyncRules.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace st::app::sync;
namespace fs = std::filesystem;
using st::catalog::Track;

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        ++g_checks;                                                                                                \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static Track track(std::string id, int durationMs = 200000) {
    Track t;
    t.id = std::move(id);
    t.name = "Song " + t.id;
    t.artists.push_back({"artist-1", "Artist"});
    t.durationMs = durationMs;
    return t;
}

using Items = std::unordered_map<std::string, ItemInfo>;
static ItemLookup lookupOf(const Items& items) {
    return [&items](const std::string& id) {
        const auto it = items.find(id);
        return it == items.end() ? ItemInfo{} : it->second;
    };
}
static ItemInfo info(ItemInfo::St st, bool synced = true, int64_t size = 0) {
    ItemInfo i;
    i.state = st;
    i.synced = synced;
    i.sizeBytes = size;
    return i;
}

static std::vector<std::string> ids(const std::vector<Track>& tracks) {
    std::vector<std::string> out;
    for (const auto& t : tracks) out.push_back(t.id);
    return out;
}

static void testStore(const fs::path& dir) {
    std::printf("store\n");
    State s;
    Rule a;
    a.id = "ytm:playlist:abc";
    a.kind = Kind::Playlist;
    a.name = "Gece Sürüşü";
    a.images = {{"https://i.example/a.jpg", 300, 300}};
    a.addedAt = 1700000000;
    a.lastSync = 1700000500;
    a.trackIds = {"yt:track0001", "yt:track0002"};
    Rule b;
    b.id = kLocalLikedId;
    b.kind = Kind::Liked;
    b.name = "Beğenilen Şarkılar";
    b.error = ListError::Network;
    b.errorDetail = "HTTP 503";
    b.failures = 2;
    b.retryAt = 1700001000;
    b.changedAt = 1700000999;   // not persisted
    s.rules = {a, b};
    s.attempts["yt:track0002"] = {2, 1700000400};

    const fs::path file = dir / "sync.json";
    CHECK(saveState(s, file));
    CHECK(!fs::exists(dir / "sync.json.tmp"));
    const State r = loadState(file);
    CHECK(r.rules.size() == 2);
    if (r.rules.size() == 2) {
        const Rule& x = r.rules[0];
        CHECK(x.id == a.id && x.kind == Kind::Playlist && x.name == a.name);
        CHECK(x.images.size() == 1 && x.images[0].url == "https://i.example/a.jpg" && x.images[0].width == 300);
        CHECK(x.addedAt == a.addedAt && x.lastSync == a.lastSync && x.trackIds == a.trackIds);
        CHECK(x.error == ListError::None && x.failures == 0);
        const Rule& y = r.rules[1];
        CHECK(y.id == kLocalLikedId && y.kind == Kind::Liked);
        CHECK(y.error == ListError::Network && y.errorDetail == "HTTP 503" && y.failures == 2 && y.retryAt == 1700001000);
        CHECK(y.changedAt == 0);
    }
    CHECK(r.attempts.size() == 1 && r.attempts.at("yt:track0002").count == 2 &&
          r.attempts.at("yt:track0002").last == 1700000400);
    CHECK(findRule(r, "liked") != nullptr && findRule(r, "nope") == nullptr);
    CHECK(r.retired.empty());

    // An older profile has no sync.json: no rules, nothing breaks.
    const State none = loadState(dir / "missing.json");
    CHECK(none.rules.empty() && none.attempts.empty());

    // Tolerant parsing: junk entries, a duplicate id, a wrong error code, bad attempts.
    const auto j = nlohmann::json::parse(R"({
        "version": 1,
        "rules": [ 5, {"n": "no id"}, {"id": "album-mbid", "k": "album", "tracks": ["a", 7, "b"], "err": 9},
                   {"id": "album-mbid", "k": "playlist"}, {"id": "x", "k": "weird"} ],
        "attempts": {"a": [1, 100], "b": "x", "c": [1], "d": [-3, 5]}
    })");
    const State t = stateFromJson(j);
    CHECK(t.rules.size() == 2);
    if (t.rules.size() == 2) {
        CHECK(t.rules[0].kind == Kind::Album && t.rules[0].trackIds == std::vector<std::string>({"a", "b"}));
        CHECK(t.rules[0].error == ListError::None);
        CHECK(t.rules[1].id == "x" && t.rules[1].kind == Kind::Playlist);
    }
    CHECK(t.attempts.size() == 2 && t.attempts.at("a").count == 1 && t.attempts.at("d").count == 0);
    // Error codes: 1 = not found, 3 = network; 2 (a rate limit older versions wrote) reads as a network error.
    const State errs = stateFromJson(
        nlohmann::json::parse(R"({"rules": [{"id": "p", "err": 1}, {"id": "q", "err": 2}, {"id": "r", "err": 3}]})"));
    CHECK(errs.rules.size() == 3);
    if (errs.rules.size() == 3) {
        CHECK(errs.rules[0].error == ListError::NotFound && errs.rules[1].error == ListError::Network);
        CHECK(errs.rules[2].error == ListError::Network);
    }

    // A damaged file with no earlier copy: set aside as .corrupt (never saved over), empty state.
    const fs::path broken = dir / "broken.json";
    {
        std::ofstream f(broken, std::ios::binary);
        f << "{ \"rules\": [ {\"id\": ";
    }
    const State d = loadState(broken);
    CHECK(d.rules.empty());
    CHECK(fs::exists(dir / "broken.json.corrupt") && !fs::exists(broken));

    // A power cut cut the file short after a save: the previous save (.old) loads.
    CHECK(saveState(s, broken));
    State more = s;
    more.attempts["z"] = {1, 5};
    CHECK(saveState(more, broken));
    fs::resize_file(broken, fs::file_size(broken) / 2);
    const State back = loadState(broken);
    CHECK(back.rules.size() == s.rules.size() && !back.attempts.contains("z"));
}

// Rules of Spotify collections an older version saved: kept apart in State::retired (their songs too, for the engine to
// hand over to the user), never wanted, never written back.
static void testRetired(const fs::path& dir) {
    std::printf("retired\n");
    const auto j = nlohmann::json::parse(R"({
        "version": 1,
        "rules": [ {"id": "spotify:collection:tracks", "k": "liked", "n": "Liked", "tracks": ["spotify:track:1"]},
                   {"id": "local:abc", "k": "playlist", "n": "Mine", "tracks": ["yt:track0001"]},
                   {"id": "spotify:playlist:p1", "k": "playlist", "tracks": ["spotify:track:2", "yt:track0002"],
                    "acct": "spotify:user:alice"},
                   {"id": "spotify:album:x", "k": "album"} ]
    })");
    const State s = stateFromJson(j);
    CHECK(s.rules.size() == 1 && s.rules[0].id == "local:abc");
    CHECK(s.retired.size() == 3);
    if (s.retired.size() == 3) {
        CHECK(s.retired[0].id == "spotify:collection:tracks" && s.retired[0].kind == Kind::Liked);
        CHECK(s.retired[1].trackIds == std::vector<std::string>({"spotify:track:2", "yt:track0002"}));
        CHECK(s.retired[2].kind == Kind::Album);
    }
    CHECK(findRule(s, "spotify:playlist:p1") == nullptr);
    CHECK(!wantedIds(s.rules).contains("spotify:track:2") && wantedIds(s.rules).contains("yt:track0001"));
    // Saved: only the kept rules.
    CHECK(toJson(s)["rules"].size() == 1);
    const fs::path file = dir / "retired.json";
    CHECK(saveState(s, file));
    const State back = loadState(file);
    CHECK(back.rules.size() == 1 && back.retired.empty());
}

static void testFilter() {
    std::printf("filter\n");
    CHECK(downloadable(track("yt:dQw4w9WgXcQ")));
    CHECK(downloadable(track("0f5c1d3e-1111-2222-3333-444455556666")));
    CHECK(downloadable(track("import:abc")));
    CHECK(!downloadable(track("")));
    CHECK(!downloadable(track("radio:9617a958-0601-11e8-ae97-52543be04c81")));
    CHECK(!downloadable(track("local:1234abcd")));
    CHECK(!downloadable(track("podcast:77")));
    Track u = track("yt:track0009");
    u.playable = false;
    CHECK(!downloadable(u));

    const std::vector<Track> list{track("a"), track("local:x"), track("b"), track("a"), track("c")};
    CHECK(ruleTrackIds(list) == std::vector<std::string>({"a", "b", "c"}));

    // Estimates: the original stream (~128 kbps AAC) + its container; unknown duration = 3.5 min.
    CHECK(estimateBytes(200000) == 200000LL * 130 / 8 + 16 * 1024);
    CHECK(estimateBytes(0) == estimateBytes(210000) && estimateBytes(60000) < estimateBytes(200000));
}

static void testPlan() {
    std::printf("plan\n");
    const int64_t now = 1'800'000'000;
    const std::vector<Track> tracks{track("t1"), track("t2"), track("t3"), track("t4"), track("t5"),
                                    track("t6"), track("t2"), track("local:9"), track("t7")};
    Items items;
    items["t1"] = info(ItemInfo::St::Done, false, 5'000'000);   // the user downloaded it
    items["t2"] = info(ItemInfo::St::Queued);
    items["t3"] = info(ItemInfo::St::Downloading);
    items["t4"] = info(ItemInfo::St::Failed);                   // attempts below
    items["t5"] = info(ItemInfo::St::Failed);
    items["t6"] = info(ItemInfo::St::Failed);
    std::unordered_map<std::string, Attempt> attempts;
    attempts["t4"] = {1, now - 2 * 3600};    // 1 attempt, 2 h ago -> retry
    attempts["t5"] = {2, now - 3600};        // 2 attempts, 1 h ago -> waits (6 h)
    attempts["t6"] = {3, now - 30 * 86400};  // gave up
    const auto blocked = [](const Track& t) { return t.id == "t7"; };
    Limits lim;
    Plan p = plan(tracks, lookupOf(items), blocked, attempts, lim, now);
    CHECK(ids(p.toQueue) == std::vector<std::string>({"t4"}));
    CHECK(p.waitingRetry == 1 && p.gaveUp == 1 && p.skippedCap == 0);
    CHECK(p.queuedBytes == estimateBytes(200000));

    // Retry schedule.
    CHECK(retryDue({0, 0}, now));
    CHECK(retryDue({1, now - 3600}, now) && !retryDue({1, now - 3599}, now));
    CHECK(retryDue({2, now - 6 * 3600}, now) && !retryDue({2, now - 3600}, now));
    CHECK(!retryDue({3, 0}, now));
    // A failed download sync knows nothing about (the user's own, or attempts pruned) is retried once.
    Items failedUnknown;
    failedUnknown["n1"] = info(ItemInfo::St::Failed, false);
    p = plan({track("n1")}, lookupOf(failedUnknown), {}, {}, lim, now);
    CHECK(p.toQueue.size() == 1);

    // New tracks, in collection order, each once.
    Items empty;
    p = plan({track("x1"), track("x2"), track("x1"), track("x3")}, lookupOf(empty), {}, {}, lim, now);
    CHECK(ids(p.toQueue) == std::vector<std::string>({"x1", "x2", "x3"}));

    // Storage cap: room for two songs after 10 MB used.
    lim.capBytes = 10'000'000 + 2 * estimateBytes(200000) + 1000;
    lim.usedBytes = 10'000'000;
    p = plan({track("c1"), track("c2"), track("c3"), track("c4")}, lookupOf(empty), {}, {}, lim, now);
    CHECK(ids(p.toQueue) == std::vector<std::string>({"c1", "c2"}));
    CHECK(p.skippedCap == 2);
    // A short track still fits after a long one did not.
    lim.capBytes = 10'000'000 + estimateBytes(60000) + 10;
    p = plan({track("long", 600000), track("short", 60000)}, lookupOf(empty), {}, {}, lim, now);
    CHECK(ids(p.toQueue) == std::vector<std::string>({"short"}) && p.skippedCap == 1);
    // Cap already exceeded: nothing.
    lim.usedBytes = lim.capBytes + 1;
    p = plan({track("z")}, lookupOf(empty), {}, {}, lim, now);
    CHECK(p.toQueue.empty() && p.skippedCap == 1);
}

static void testDrop() {
    std::printf("drop\n");
    Rule a, b;
    a.id = "A";
    a.trackIds = {"1", "2", "3"};
    b.id = "B";
    b.trackIds = {"3", "4"};
    const auto wanted = wantedIds({a, b});
    CHECK(wanted.size() == 4 && wanted.contains("4") && !wanted.contains("5"));

    const std::vector<std::pair<std::string, ItemInfo>> items{
        {"1", info(ItemInfo::St::Done)},                 // wanted
        {"5", info(ItemInfo::St::Done, true, 100)},      // sync download no rule wants
        {"6", info(ItemInfo::St::Done, false, 100)},     // the user's own: never
        {"7", info(ItemInfo::St::Queued)},               // queued by sync, not wanted -> cancel
        {"8", info(ItemInfo::St::Failed)},               // failed sync item -> cancel
        {"9", info(ItemInfo::St::Downloading)},          // downloading -> cancel
        {"10", info(ItemInfo::St::Queued, false)},       // the user's queued download: never
    };
    Drop d = dropped(items, wanted, false);
    CHECK(d.remove.empty());
    CHECK(d.cancel.size() == 3);
    d = dropped(items, wanted, true);
    CHECK(d.remove == std::vector<std::string>({"5"}));
    CHECK(d.cancel.size() == 3);
    // Removing rule B: "4" is no longer wanted, "3" still is (rule A).
    const auto wantedA = wantedIds({a});
    d = dropped({{"3", info(ItemInfo::St::Done)}, {"4", info(ItemInfo::St::Done)}}, wantedA, true);
    CHECK(d.remove == std::vector<std::string>({"4"}));

    CHECK(suspiciousShrink(120, 0));
    CHECK(!suspiciousShrink(0, 0) && !suspiciousShrink(120, 3) && !suspiciousShrink(5, 6));
}

static void testProgress() {
    std::printf("progress\n");
    Rule r;
    r.trackIds = {"1", "2", "3", "4", "5", "6"};
    Items items;
    items["1"] = info(ItemInfo::St::Done);
    items["2"] = info(ItemInfo::St::Done, false);
    items["3"] = info(ItemInfo::St::Queued);
    items["4"] = info(ItemInfo::St::Downloading);
    items["5"] = info(ItemInfo::St::Failed);
    const Progress p = progress(r, lookupOf(items));
    CHECK(p.total == 6 && p.done == 2 && p.active == 2 && p.failed == 1);
}

static void testSchedule() {
    std::printf("schedule\n");
    const int64_t now = 1'800'000'000;
    Rule pl;
    pl.id = "ytm:playlist:x";
    pl.kind = Kind::Playlist;
    Rule liked;
    liked.id = kLocalLikedId;
    liked.kind = Kind::Liked;
    Rule album;
    album.id = "ytm:album:y";
    album.kind = Kind::Album;
    Rule local;
    local.id = "local:abc";
    local.kind = Kind::Playlist;

    CHECK(ruleDue(pl, now, false));   // never listed
    pl.retryAt = now + 10;
    CHECK(!ruleDue(pl, now, false));  // backing off
    pl.retryAt = 0;

    pl.lastSync = now - 10 * 60;
    CHECK(!ruleDue(pl, now, false));
    CHECK(ruleDue(pl, now + 35 * 60, false));   // 45 min periodic
    // A change after the listing: listed once it is kChangeDebounceSec old.
    pl.changedAt = now - 2;
    CHECK(!ruleDue(pl, now, false));
    pl.changedAt = now - 6;
    CHECK(ruleDue(pl, now, false));
    pl.lastSync = now - 30;
    pl.changedAt = now - 10;
    CHECK(ruleDue(pl, now, false));             // also right after a listing
    pl.changedAt = now - 40;
    CHECK(!ruleDue(pl, now, false));            // a change the listing already saw
    // Pending tracks: listed again after 30 min.
    pl.changedAt = 0;
    pl.lastSync = now - 31 * 60;
    CHECK(ruleDue(pl, now, true) && !ruleDue(pl, now, false));
    // The clock went back.
    pl.lastSync = now + 3600;
    CHECK(ruleDue(pl, now, false));

    CHECK(relistInterval(pl) == 45 * 60 && relistInterval(liked) == 45 * 60 && relistInterval(album) == 24 * 3600);
    CHECK(relistInterval(local) == 45 * 60);
    liked.lastSync = now - 600;
    CHECK(!ruleDue(liked, now, false));
    liked.changedAt = now - 60;           // a like after the listing
    CHECK(ruleDue(liked, now, false));
    album.lastSync = now - 23 * 3600;
    CHECK(!ruleDue(album, now, false) && ruleDue(album, now + 3600, false));
    local.lastSync = now - 1;
    local.changedAt = now - 5;
    CHECK(!ruleDue(local, now, false));   // changedAt older than the listing
    local.changedAt = now;
    CHECK(ruleDue(local, now + 5, false));

    CHECK(backoffSeconds(1) == 60 && backoffSeconds(2) == 300 && backoffSeconds(3) == 900);
    CHECK(backoffSeconds(4) == 3600 && backoffSeconds(40) == 3600 && backoffSeconds(0) == 60);
}

static void testExclude(const fs::path& dir) {
    std::printf("exclude\n");
    Rule r;
    r.id = "ytm:playlist:x";
    r.trackIds = {"a", "b", "c"};
    CHECK(!isExcluded(r, "b"));
    CHECK(exclude(r, track("b"), 1700000000));
    CHECK(isExcluded(r, "b") && r.trackIds == std::vector<std::string>({"a", "c"}));
    CHECK(r.excluded.size() == 1 && r.excluded[0].name == "Song b" && r.excluded[0].artists == "Artist" &&
          r.excluded[0].at == 1700000000);
    CHECK(!exclude(r, track("b"), 1700000001));   // once
    CHECK(r.excluded.size() == 1);
    CHECK(!exclude(r, track(""), 1));               // no id
    // A listing leaves excluded songs out (so they are never planned, never counted as missing).
    const auto listed = withoutExcluded(r, {track("a"), track("b"), track("c"), track("d")});
    CHECK(ids(listed) == std::vector<std::string>({"a", "c", "d"}));
    CHECK(ruleTrackIds(listed) == std::vector<std::string>({"a", "c", "d"}));
    const Plan p = plan(listed, lookupOf({}), {}, {}, Limits{}, 1700000000);
    CHECK(ids(p.toQueue) == std::vector<std::string>({"a", "c", "d"}));
    // Progress counts only what the rule keeps.
    Rule counted = r;
    counted.trackIds = ruleTrackIds(listed);
    const Progress pr = progress(counted, lookupOf({{"a", info(ItemInfo::St::Done)}, {"b", info(ItemInfo::St::Done)}}));
    CHECK(pr.total == 3 && pr.done == 1);
    // Round trip; an old file (no "ex") loads without exclusions; an excluded id listed in "tracks" is dropped.
    State s;
    s.rules.push_back(r);
    const fs::path file = dir / "exclude.json";
    CHECK(saveState(s, file));
    const State back = loadState(file);
    CHECK(back.rules.size() == 1 && back.rules[0].excluded.size() == 1 && back.rules[0].excluded[0].id == "b");
    CHECK(back.rules[0].excluded[0].name == "Song b" && back.rules[0].excluded[0].at == 1700000000);
    CHECK(back.rules[0].trackIds == std::vector<std::string>({"a", "c"}));
    auto j = toJson(s);
    j["rules"][0]["tracks"] = {"a", "b", "c"};
    j["rules"][0]["ex"].push_back({"", "x", "y", 1});      // no id: skipped
    j["rules"][0]["ex"].push_back({"b", "again", "", 2});  // duplicate: skipped
    j["rules"][0]["ex"].push_back("junk");
    const State tol = stateFromJson(j);
    CHECK(tol.rules.size() == 1 && tol.rules[0].excluded.size() == 1);
    CHECK(tol.rules[0].trackIds == std::vector<std::string>({"a", "c"}));
    auto old = toJson(s);
    old["rules"][0].erase("ex");
    CHECK(stateFromJson(old).rules[0].excluded.empty());
    // Letting it back in.
    CHECK(include(r, "b") && !isExcluded(r, "b") && r.excluded.empty());
    CHECK(!include(r, "b"));
    CHECK(ids(withoutExcluded(r, {track("a"), track("b")})) == std::vector<std::string>({"a", "b"}));
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    // Per process: parallel runs (several checkouts) must not delete each other's files.
    const fs::path dir = fs::path(tmp) / (L"shadetube_sync_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    testStore(dir);
    testRetired(dir);
    testFilter();
    testPlan();
    testDrop();
    testProgress();
    testSchedule();
    testExclude(dir);

    fs::remove_all(dir, ec);
    if (g_failures) {
        std::printf("\n%d of %d check(s) FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("\nall %d sync checks passed\n", g_checks);
    return 0;
}
