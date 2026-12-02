// Developer test for several queues (offline):
//   1. player/Queues: the set (one queue at first, "Sıra n" names and their numbers, the limit, rename, activate, remove),
//      one queue's part of session.json (a shuffled play order and its item order survive, the slot is found again by
//      the current song's id, the 500-slot window, older files without ranks) and the whole set's JSON, tolerant of
//      damaged files (unknown active queue, duplicate ids, more than ten queues, wrong types).
//   2. A real player::Player on generated WAVs (volume 0, like playback_test): switching keeps each queue's songs,
//      slot, position, context, shuffle order and repeat; a switch while playing plays the other queue's song from its
//      position, a switch while paused only shows it; "Yeni sıra" stops on an empty queue; "Kuyruğu yeni sıraya taşı"
//      moves the upcoming songs (play order kept) and leaves the playing one alone; rename / delete (the active one
//      hands over to its neighbour) / the limit of ten; the command filter (listen together) refuses all of it; and a
//      new Player restores every queue from session.json, unshuffling back to the context's order.
//   queues_test
// Runs in a temporary profile (SHADETUBE_DATA_DIR) and needs an audio output device for part 2.
#include "core/Dispatcher.h"
#include "core/Settings.h"
#include "player/Player.h"
#include "player/Queues.h"
#include "youtube/MatchService.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using st::RepeatMode;
using st::catalog::Track;
using st::player::QueueSet;
using st::player::QueueState;
using json = nlohmann::json;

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

Track T(const std::string& id, const std::string& name = {}, const std::string& artist = "X") {
    Track t;
    t.id = id;
    t.name = name.empty() ? "Song " + id : name;
    t.artists = {{"", artist}};
    t.durationMs = 8000;
    return t;
}

QueueState stateOf(int n, const std::string& prefix, int pos) {
    QueueState s;
    for (int i = 0; i < n; ++i) s.items.push_back(T(prefix + std::to_string(i)));
    s.order.resize(static_cast<size_t>(n));
    std::iota(s.order.begin(), s.order.end(), 0);
    s.pos = pos;
    s.context = {"playlist:local:" + prefix, L"Liste " + std::wstring(prefix.begin(), prefix.end())};
    return s;
}

std::vector<std::string> playIds(const std::vector<Track>& items, const std::vector<int>& order) {
    std::vector<std::string> ids;
    for (int i : order) ids.push_back(items[static_cast<size_t>(i)].id);
    return ids;
}

std::vector<std::string> itemIds(const std::vector<Track>& items) {
    std::vector<std::string> ids;
    for (const auto& t : items) ids.push_back(t.id);
    return ids;
}

// ---- 1. the model ---------------------------------------------------------------------------------------------------

void testSet() {
    std::printf("the queue set\n");
    QueueSet set;
    CHECK(set.size() == 1 && set.active() == 0 && !set.full());
    CHECK(set.displayName(0) == L"Sıra 1");
    CHECK(set.nextNumber() == 2);
    const int a = set.add(L"  Çalışma \n");
    CHECK(a == 1 && set.at(1).name == L"Çalışma" && set.displayName(1) == L"Çalışma");
    const int b = set.add({});
    CHECK(b == 2 && set.displayName(2) == L"Sıra 3");
    CHECK(set.at(0).id != set.at(1).id && set.at(1).id != set.at(2).id);
    CHECK(set.indexOf(set.at(2).id) == 2 && set.indexOf(999) == -1);
    // The limit.
    while (!set.full()) CHECK(set.add(L"x") >= 0);
    CHECK(set.size() == QueueSet::kMax);
    CHECK(set.add(L"one too many") == -1 && set.size() == QueueSet::kMax);
    // Rename: trimmed, clamped, "" = the numbered name.
    CHECK(set.rename(1, std::wstring(60, L'a')) && set.at(1).name.size() == static_cast<size_t>(QueueSet::kMaxName));
    CHECK(set.rename(1, L"   ") && set.displayName(1) == L"Sıra 2");
    CHECK(!set.rename(42, L"x"));
    // Remove: never the active one or a bad index; the numbers come free again.
    CHECK(!set.remove(0));
    CHECK(set.remove(2));
    CHECK(set.size() == QueueSet::kMax - 1 && set.nextNumber() == 3);
    const int c = set.add(L"");
    CHECK(set.displayName(c) == L"Sıra 3");
    // Activate: the active queue's content goes into its entry, the other one's comes out (moved).
    QueueSet two;
    two.add(L"Parti", stateOf(4, "p", 2));
    CHECK(!two.activate(0, stateOf(3, "a", 1)).has_value());   // already active: nothing changes
    CHECK(!two.activate(7, {}).has_value());
    auto out = two.activate(1, stateOf(3, "a", 1));
    CHECK(out.has_value() && out->items.size() == 4 && out->pos == 2 && out->context.uri == "playlist:local:p");
    CHECK(two.active() == 1 && two.at(1).state.items.empty());
    CHECK(two.at(0).state.items.size() == 3 && two.at(0).state.pos == 1);
    auto back = two.activate(0, std::move(*out));
    CHECK(back.has_value() && back->items.size() == 3 && back->pos == 1 && two.at(1).state.items.size() == 4);
    // Removing a queue before the active one keeps the active one.
    QueueSet three;
    three.add(L"B");
    three.add(L"C");
    three.activate(2, {});
    CHECK(three.remove(0) && three.active() == 1 && three.displayName(1) == L"C");
    CHECK(!three.remove(1));
    CHECK(three.remove(0) && three.size() == 1 && !three.remove(0));   // the last one stays
}

void testNormalize() {
    std::printf("a queue's state, normalized\n");
    QueueState s = stateOf(5, "n", 9);
    s.order = {0, 0, 1};   // not a permutation
    CHECK(s.normalize());
    CHECK(s.order == std::vector<int>({0, 1, 2, 3, 4}) && s.pos == 4);
    QueueState named = stateOf(5, "m", 3);
    named.order = {4, 3, 2, 1, 0};   // playing slot 3 = item 1
    named.items[2].name.clear();     // a nameless item goes; the slot stays on the same song
    CHECK(named.normalize());
    CHECK(named.items.size() == 4 && named.order.size() == 4);
    CHECK(named.items[static_cast<size_t>(named.order[static_cast<size_t>(named.pos)])].id == "m1");
    QueueState empty;
    CHECK(!empty.normalize() && empty.pos == -1);
}

void testStateJson() {
    std::printf("one queue in session.json\n");
    // A shuffled queue: the play order and the item order both come back.
    QueueState s = stateOf(6, "s", 2);
    s.order = {3, 0, 5, 1, 4, 2};
    s.positionMs = 61234;
    s.shuffle = true;
    s.repeat = RepeatMode::One;
    s.items[4].queued = true;
    s.items[5].recommended = true;
    const json j = QueueSet::stateToJson(s);
    CHECK(j.value("pos", -1) == 2 && j.value("curId", "") == "s5" && j.value("positionMs", 0) == 61234);
    CHECK(j.value("contextUri", "") == "playlist:local:s" && j.value("shuffle", false) && j.value("repeat", 0) == 2);
    const QueueState r = QueueSet::stateFromJson(j);
    CHECK(playIds(r.items, r.order) == playIds(s.items, s.order));
    CHECK(itemIds(r.items) == itemIds(s.items));   // the context's order (unshuffle gives it back)
    CHECK(r.pos == 2 && r.positionMs == 61234 && r.shuffle && r.repeat == RepeatMode::One);
    CHECK(r.context.name == L"Liste s");
    CHECK(r.items[4].queued && r.items[5].recommended && !r.items[0].queued);
    // A nameless item in the file: dropped, the slot found again by the current song's id.
    json broken = j;
    broken["items"][0]["n"] = "";
    const QueueState rb = QueueSet::stateFromJson(broken);
    CHECK(rb.items.size() == 5 && rb.items[static_cast<size_t>(rb.order[static_cast<size_t>(rb.pos)])].id == "s5");
    // An older session.json (no ranks, no shuffle / repeat): the play order as the item order.
    json old = j;
    for (auto& it : old["items"]) it.erase("o");
    old.erase("shuffle");
    old.erase("repeat");
    const QueueState ro = QueueSet::stateFromJson(old);
    CHECK(itemIds(ro.items) == playIds(s.items, s.order));
    CHECK(ro.order == std::vector<int>({0, 1, 2, 3, 4, 5}) && ro.pos == 2 && !ro.shuffle && ro.repeat == RepeatMode::Off);
    // Duplicate ranks (a hand-edited file): the play order is the item order.
    json dup = j;
    for (auto& it : dup["items"]) it["o"] = 1;
    const QueueState rd = QueueSet::stateFromJson(dup);
    CHECK(rd.order == std::vector<int>({0, 1, 2, 3, 4, 5}));
    // The window: 500 slots, from 100 before the playing one (less when the queue ends sooner).
    QueueState big = stateOf(1000, "b", 400);
    const json jb = QueueSet::stateToJson(big);
    CHECK(jb["items"].size() == 500 && jb.value("pos", -1) == 100 && jb["items"][0].value("id", "") == "b300");
    QueueState late = stateOf(700, "c", 690);
    const json jl = QueueSet::stateToJson(late);
    CHECK(jl["items"].size() == 500 && jl.value("pos", -1) == 490);
    const QueueState rl = QueueSet::stateFromJson(jl);
    CHECK(rl.items[static_cast<size_t>(rl.order[static_cast<size_t>(rl.pos)])].id == "c690");
    // Junk.
    CHECK(QueueSet::stateFromJson(json::array()).items.empty());
    CHECK(QueueSet::stateFromJson(json{{"items", "x"}}).items.empty());
    CHECK(QueueSet::stateFromJson(json{{"items", json::array({1, "x", json::object()})}}).items.empty());
}

void testSetJson() {
    std::printf("the set in session.json\n");
    QueueSet set;
    set.add(L"Çalışma", stateOf(5, "w", 3));
    set.add(L"Parti", stateOf(2, "p", 0));
    set.add(L"");
    set.rename(0, L"Akşam");
    set.activate(2, stateOf(4, "a", 1));   // "Parti" plays; "Akşam" keeps its 4 songs
    const json j = set.toJson();
    CHECK(!j["list"][2].contains("state"));   // the active one is the session's top level
    QueueSet r;
    CHECK(r.fromJson(j));
    CHECK(r.size() == 4 && r.active() == 2);
    CHECK(r.displayName(0) == L"Akşam" && r.displayName(1) == L"Çalışma" && r.displayName(2) == L"Parti");
    CHECK(r.displayName(3) == L"Sıra 4");
    CHECK(r.at(0).state.items.size() == 4 && r.at(0).state.pos == 1);
    CHECK(r.at(1).state.items.size() == 5 && r.at(1).state.pos == 3 && r.at(1).state.context.uri == "playlist:local:w");
    CHECK(r.at(2).state.items.empty() && r.at(3).state.items.empty());
    for (int i = 0; i < 4; ++i) CHECK(r.at(i).id == set.at(i).id);
    const int added = r.add(L"Yeni");
    CHECK(added == 4 && r.at(4).id > set.at(3).id);   // ids are never reused
    // Damaged lists fall back to one queue, or keep what can be kept.
    QueueSet d;
    CHECK(!d.fromJson(json::object()) && d.size() == 1);
    CHECK(!d.fromJson(json{{"active", 77}, {"list", j["list"]}}) && d.size() == 1);   // the active one is missing
    CHECK(!d.fromJson(json{{"active", "x"}, {"list", 3}}) && d.size() == 1);
    json dup = j;
    dup["list"].push_back(j["list"][0]);   // a duplicate id
    dup["list"].push_back(json{{"id", "bad"}});
    dup["list"].push_back(json{{"id", 99}, {"num", 2}, {"name", 5}});   // a number in use, a name of the wrong type
    CHECK(d.fromJson(dup) && d.size() == 5);
    CHECK(d.displayName(4) == L"Sıra 5");
    json many = json{{"active", 30}, {"list", json::array()}};
    for (int i = 20; i <= 40; ++i) many["list"].push_back(json{{"id", i}, {"num", i - 19}});
    CHECK(d.fromJson(many) && d.size() == QueueSet::kMax && d.indexOf(30) >= 0 && d.active() == d.indexOf(30));
}

// ---- 2. the real Player ---------------------------------------------------------------------------------------------
void writeWav(const fs::path& path, uint32_t ms) {
    constexpr uint32_t rate = 44100, channels = 2;
    const uint32_t frames = rate * ms / 1000;
    std::vector<int16_t> pcm(frames * channels);
    for (uint32_t i = 0; i < frames; ++i)
        pcm[i * 2] = pcm[i * 2 + 1] = static_cast<int16_t>(6000 * std::sin(2 * 3.14159265358979 * 330 * i / rate));
    const uint32_t data = static_cast<uint32_t>(pcm.size() * 2);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4);
    u32(36 + data);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(channels);
    u32(rate);
    u32(rate * channels * 2);
    u16(channels * 2);
    u16(16);
    f.write("data", 4);
    u32(data);
    f.write(reinterpret_cast<const char*>(pcm.data()), data);
}

template <class F>
bool pumpUntil(F done, DWORD timeoutMs) {
    const DWORD start = GetTickCount();
    while (!done()) {
        if (GetTickCount() - start > timeoutMs) return false;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    return true;
}

std::vector<Track> songs(const std::string& prefix, int n) {
    std::vector<Track> out;
    for (int i = 0; i < n; ++i) out.push_back(T(prefix + std::to_string(i)));
    return out;
}

std::string currentId(const st::player::Player& p) { return p.current() ? p.current()->id : std::string{}; }

std::vector<std::string> playOrder(const st::player::Player& p) { return playIds(p.items(), p.order()); }

void testPlayer(const fs::path& tmp) {
    std::printf("player: several queues (local WAVs, volume 0)\n");
    st::Dispatcher::init();
    const fs::path wav = tmp / L"tone.wav";
    writeWav(wav, 8000);
    st::youtube::MatchService matcher{YoutubeExplode::YoutubeClient()};
    std::vector<std::string> shuffledA;
    {
        st::player::Player p(matcher);
        p.setVolume(0.f);
        p.setShuffle(false);
        p.setRepeat(RepeatMode::Off);
        p.localFileFor = [&](const std::string&) { return wav.wstring(); };
        auto playing = [&] { return p.status() == st::player::Status::Playing; };

        // Queue 1: an album, the fourth song playing from 3 s.
        p.playContext(songs("a", 8), 3, {"album:a", L"Albüm A"});
        CHECK(pumpUntil(playing, 5000));
        p.seek(3000);
        CHECK(pumpUntil([&] { return p.positionMs() >= 3000; }, 3000));
        CHECK(p.queues().size() == 1 && p.queues().active() == 0);

        // "Yeni sıra": an empty queue plays nothing; queue 1 waits on its song.
        const uint64_t gen0 = p.queueGeneration();
        const int b = p.newQueue(L"Parti");
        CHECK(b == 1 && p.queues().active() == 1 && p.queues().displayName(1) == L"Parti");
        CHECK(p.current() == nullptr && p.status() == st::player::Status::Idle && p.items().empty());
        CHECK(p.queueGeneration() != gen0);
        CHECK(p.queueSize(0) == 8 && p.queueSize(1) == 0);
        CHECK(p.queues().at(0).state.positionMs >= 3000 && currentId(p).empty());
        CHECK(p.queues().at(0).state.context.name == L"Albüm A");

        // Queue 2: another list, shuffled, repeat one.
        p.playContext(songs("b", 5), 0, {"playlist:local:b", L"Liste B"});
        CHECK(pumpUntil(playing, 5000));
        p.setShuffle(true);
        p.setRepeat(RepeatMode::One);
        const std::vector<std::string> orderB = playOrder(p);
        const std::string curB = currentId(p);

        // Back to queue 1 while playing: its song plays from where it was, its modes come back.
        CHECK(p.switchQueue(0));
        CHECK(currentId(p) == "a3" && p.context().uri == "album:a");
        CHECK(!p.shuffle() && p.repeat() == RepeatMode::Off);
        CHECK(!st::Settings::get().shuffle && st::Settings::get().repeat == RepeatMode::Off);   // the active queue's
        CHECK(pumpUntil(playing, 5000));
        CHECK(p.positionMs() >= 2500);   // from its position, not from the start
        CHECK(p.queues().at(1).state.shuffle && p.queues().at(1).state.repeat == RepeatMode::One);
        CHECK(!p.switchQueue(0) && !p.switchQueue(5));   // already active / no such queue

        // Shuffle per queue: queue 1 shuffles on its own, queue 2's order is untouched.
        p.setShuffle(true);
        shuffledA = playOrder(p);
        CHECK(shuffledA.size() == 8 && currentId(p) == "a3" && p.currentOrderIndex() == 0);

        // A switch while paused shows the other queue's song at its place and loads nothing.
        p.pause();
        CHECK(pumpUntil([&] { return p.status() == st::player::Status::Paused; }, 3000));
        CHECK(p.switchQueue(1));
        CHECK(p.status() == st::player::Status::Paused && currentId(p) == curB);
        CHECK(playOrder(p) == orderB && p.shuffle() && p.repeat() == RepeatMode::One);
        CHECK(st::Settings::get().shuffle && st::Settings::get().repeat == RepeatMode::One);
        pumpUntil([] { return false; }, 300);
        CHECK(p.status() == st::player::Status::Paused);   // still nothing loaded
        p.play();
        CHECK(pumpUntil(playing, 5000) && currentId(p) == curB);

        // Back again: queue 1's shuffled order is exactly as it was left.
        CHECK(p.switchQueue(0));
        CHECK(playOrder(p) == shuffledA && p.shuffle());
        CHECK(pumpUntil(playing, 5000));

        // "Kuyruğu yeni sıraya taşı": the upcoming 7 songs leave (in their play order); a3 goes on.
        const std::vector<std::string> upcoming(shuffledA.begin() + 1, shuffledA.end());
        const int moved = p.moveUpcomingToNewQueue(L"Sonra");
        CHECK(moved == 2 && p.queues().size() == 3 && p.queues().active() == 0);
        CHECK(p.order().size() == 1 && currentId(p) == "a3" && p.isPlaying());
        const QueueState& sonra = p.queues().at(2).state;
        CHECK(playIds(sonra.items, sonra.order) == upcoming && sonra.pos == 0 && sonra.positionMs == 0);
        CHECK(sonra.context.uri == "album:a" && sonra.shuffle);
        // Its items are in the album's order (an unshuffle there gives the album order of what moved).
        std::vector<std::string> sortedUpcoming = upcoming;
        std::sort(sortedUpcoming.begin(), sortedUpcoming.end());
        CHECK(itemIds(sonra.items) == sortedUpcoming);
        CHECK(p.moveUpcomingToNewQueue(L"x") == -1);   // nothing left to move

        // Rename; the filter (listen together) refuses every queue command.
        CHECK(p.renameQueue(2, L"  Sonra dinle  ") && p.queues().displayName(2) == L"Sonra dinle");
        int asked = 0;
        p.commandFilter = [&](st::player::Player::Command c, const st::player::Player::CommandArgs&) {
            if (c == st::player::Player::Command::SwitchQueue || c == st::player::Player::Command::EditQueues) ++asked;
            return true;
        };
        CHECK(!p.switchQueue(1) && p.newQueue(L"x") == -1 && !p.renameQueue(1, L"y") && !p.deleteQueue(1));
        CHECK(asked == 4 && p.queues().size() == 3 && p.queues().active() == 0 && currentId(p) == "a3");
        p.commandFilter = nullptr;

        // Persistence: every queue comes back in a new player.
        p.saveSession();
        {
            st::player::Player r(matcher);
            r.restoreSession();
            CHECK(r.queues().size() == 3 && r.queues().active() == 0);
            CHECK(r.queues().displayName(1) == L"Parti" && r.queues().displayName(2) == L"Sonra dinle");
            CHECK(currentId(r) == "a3" && r.order().size() == 1 && r.status() == st::player::Status::Paused);
            const QueueState& rb = r.queues().at(1).state;
            CHECK(playIds(rb.items, rb.order) == orderB && rb.shuffle && rb.repeat == RepeatMode::One);
            CHECK(rb.items[static_cast<size_t>(rb.order[static_cast<size_t>(rb.pos)])].id == curB);
            CHECK(rb.context.name == L"Liste B");
            const QueueState& rs = r.queues().at(2).state;
            CHECK(playIds(rs.items, rs.order) == upcoming);
        }

        // Unshuffle after a restart gives the context's order back (the saved item ranks).
        CHECK(p.switchQueue(2));
        CHECK(pumpUntil(playing, 5000));
        p.saveSession();
        {
            st::player::Player r(matcher);
            r.restoreSession();
            CHECK(r.queues().active() == 2 && playOrder(r) == upcoming);
            r.setShuffle(false);
            CHECK(itemIds(r.items()) == sortedUpcoming && playOrder(r) == sortedUpcoming);
            CHECK(currentId(r) == upcoming.front());
        }

        // Delete: another queue at once; the active one hands over to its neighbour (playing on).
        CHECK(p.deleteQueue(1) && p.queues().size() == 2 && p.queues().active() == 1);
        CHECK(p.queues().displayName(0) == L"Sıra 1" && p.queues().displayName(1) == L"Sonra dinle");
        CHECK(p.deleteQueue(1));
        CHECK(p.queues().size() == 1 && p.queues().active() == 0 && currentId(p) == "a3");
        CHECK(pumpUntil(playing, 5000));
        CHECK(!p.deleteQueue(0));   // the last queue stays

        // The limit: ten queues in all.
        for (int i = 0; i < QueueSet::kMax - 1; ++i) CHECK(p.newQueue() >= 0);
        CHECK(p.queues().size() == QueueSet::kMax && p.newQueue(L"x") == -1);
        CHECK(p.queues().displayName(QueueSet::kMax - 1) == L"Sıra 10");
        pumpUntil([] { return false; }, 200);
    }
    {
        // A session.json of an older version (no "queues"): one queue, the saved songs in it.
        std::ofstream f(tmp / L"profile" / L"session.json", std::ios::trunc);
        f << R"({"pos":1,"curId":"o1","positionMs":5000,"contextUri":"album:o","contextName":"Eski",)"
             R"("items":[{"id":"o0","n":"Old 0"},{"id":"o1","n":"Old 1"},{"id":"o2","n":"Old 2"}]})";
    }
    {
        st::player::Player r(matcher);
        r.restoreSession();
        CHECK(r.queues().size() == 1 && currentId(r) == "o1" && r.positionMs() == 5000 && r.context().name == L"Eski");
    }
    st::Dispatcher::shutdown();
}

} // namespace

int wmain() {
    const fs::path tmp = fs::temp_directory_path() / (L"shadetube_queues_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp / L"profile");
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", (tmp / L"profile").c_str());   // never the user's profile
    testSet();
    testNormalize();
    testStateJson();
    testSetJson();
    testPlayer(tmp);
    fs::remove_all(tmp, ec);
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
