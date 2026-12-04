// Developer test for Günün listesi (app/Daylist), on synthetic histories of ten weeks (offline):
//   periods      the part of the day and the day type for a clock time (boundaries, nights after midnight, Friday
//                night is a weekend night, Sunday evening a weekday evening), keys round-trip and grow with time
//   picks        a list favours what the user plays in that part on that kind of day (mornings, lunchtimes, evenings,
//                weekend nights), its genres and mood; podcasts, radio and skipped songs never appear; per-artist cap
//   stability    the same within a part (also with a few new plays), another list in the next part and on the next day
//   thin         hidden while the history is too thin (few songs, nothing in this part, only old plays)
//   exclusions   the shown list leaves out the kara liste, skipped explicit songs and snoozed songs; the reserve moves
//                up; too few left hides it
//   fresh        fresh songs: no known songs or duplicates, one after every four familiar ones, flags aligned
//   titles       the title and the "why" line in Turkish, English, German, Japanese and Russian
//   timing       300 000 plays over 20 000 songs
//   daylist_test
#include "app/Blacklist.h"
#include "app/ContentFilter.h"
#include "app/Daylist.h"
#include "app/Snooze.h"
#include "core/I18n.h"
#include "core/Utf.h"

#include "../TestEnv.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
using daylist::Mood;
using daylist::Part;
using daylist::Period;
using smart::List;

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
constexpr int64_t kOffset = 3 * 3'600;   // the test's wall clock: UTC+3 all year (Türkiye)

// Local seconds of a wall-clock time, and the unix time of it.
int64_t localAt(int y, int mo, int d, int h, int mi = 0) { return listen::daysFromCivil(y, mo, d) * kDay + h * 3'600 + mi * 60; }
int64_t unixAt(int y, int mo, int d, int h, int mi = 0) { return localAt(y, mo, d, h, mi) - kOffset; }

std::string u8(const std::wstring& w) { return toUtf8(w); }

// ---- A synthetic listener ------------------------------------------------------------------------------------------
// Weekday mornings: calm acoustic songs ("Sabah" artists); weekday lunchtimes: pop ("Öğle"); evenings Sunday to
// Thursday: indie ("Akşam"); Friday and Saturday nights: house ("Hafta"); every afternoon and weekend morning: a few
// all-day favourites ("Gün"). Plus a podcast and a station every morning and a song that is always skipped.
struct History {
    smart::Input in;
    std::vector<uint32_t> morning, noon, evening, weekend, allDay;
    uint32_t podcast = 0, station = 0, skipped = 0;

    uint32_t song(const std::string& artist, const std::string& name, const std::string& id = {}) {
        ListenStats::Track t;
        t.id = id.empty() ? "mb-" + artist + "-" + name : id;
        t.name = name;
        t.artists = {{"a-" + artist, artist}};
        t.albumName = artist + " album";
        t.durationMs = 200'000;
        in.tracks.push_back(t);
        return static_cast<uint32_t>(in.tracks.size() - 1);
    }
    void group(std::vector<uint32_t>& out, const std::string& prefix, int artists, int songsEach) {
        for (int a = 0; a < artists; ++a)
            for (int s = 0; s < songsEach; ++s)
                out.push_back(song(prefix + " " + std::to_string(a), prefix + " song " + std::to_string(a) + "." + std::to_string(s)));
    }
    void play(uint32_t track, int64_t unix, int64_t ms = 200'000) { in.plays.push_back({track, unix, ms, false}); }

    // Ten weeks of listening: the days from 2026-09-28 up to (not including) `untilDay` (listen::daysFromCivil).
    explicit History(int64_t untilDay) {
        group(morning, "Sabah", 15, 4);
        group(noon, "Öğle", 10, 3);
        group(evening, "Akşam", 15, 4);
        group(weekend, "Hafta", 12, 4);
        group(allDay, "Gün", 5, 2);
        podcast = song("Pod", "Episode", "podcast:0123456789abcdef");
        station = song("Radio", "Station", "radio:abc");
        skipped = song("Sabah 0", "Always skipped");
        size_t m = 0, n = 0, e = 0, w = 0, a = 0;
        for (int64_t d = listen::daysFromCivil(2026, 9, 28); d < untilDay; ++d) {
            const int wd = listen::weekday(d);
            const int64_t base = d * kDay - kOffset;   // unix time of local midnight
            auto at = [&](int h, int mi) { return base + h * 3'600 + mi * 60; };
            if (wd < 5) {
                for (const auto& [h, mi] : {std::pair{7, 30}, {8, 15}, {9, 0}}) play(morning[m++ % morning.size()], at(h, mi));
                for (const auto& [h, mi] : {std::pair{12, 30}, {13, 15}}) play(noon[n++ % noon.size()], at(h, mi));
                play(podcast, at(8, 45), 1'500'000);
                play(station, at(7, 0), 3'600'000);
                play(skipped, at(9, 30), 10'000);
            }
            if (wd == 6 || wd <= 3)   // Sunday to Thursday evenings (a weekday evening: work the next morning)
                for (const int h : {19, 20, 21}) play(evening[e++ % evening.size()], at(h, 0));
            if (wd == 4 || wd == 5) {   // Friday and Saturday nights, on past midnight
                for (const auto& [h, mi] : {std::pair{22, 30}, {23, 15}}) play(weekend[w++ % weekend.size()], at(h, mi));
                if (d + 1 < untilDay)
                    for (const auto& [h, mi] : {std::pair{24, 30}, {25, 15}}) play(weekend[w++ % weekend.size()], at(h, mi));
            }
            play(allDay[a++ % allDay.size()], at(16, 0));
            if (wd >= 5) play(allDay[a++ % allDay.size()], at(10, 0));
        }
    }
    void finish(int64_t now) {
        std::sort(in.plays.begin(), in.plays.end(), [](const auto& x, const auto& y) { return x.startedAt < y.startedAt; });
        in.now = now;
        in.clock = [](int64_t unix) { return unix + kOffset; };
    }
    std::optional<List> build(int64_t now) {
        finish(now);
        return daylist::build(in, known());
    }

    static daylist::Known known() {
        daylist::Known k;
        k.genres = [](const ListenStats::Track& t) -> std::vector<std::string> {
            const std::string& a = t.artists.empty() ? std::string{} : t.artists[0].name;
            if (a.rfind("Sabah", 0) == 0) return {"Acoustic", "folk"};
            if (a.rfind("Öğle", 0) == 0) return {"pop"};
            if (a.rfind("Akşam", 0) == 0) return {"indie", "indie rock"};
            if (a.rfind("Hafta", 0) == 0) return {"house", "dance"};
            if (a.rfind("Gün", 0) == 0) return {"pop", "rock"};
            return {};
        };
        k.sound = [](const ListenStats::Track& t) -> daylist::Sound {
            const std::string& a = t.artists.empty() ? std::string{} : t.artists[0].name;
            if (a.rfind("Sabah", 0) == 0) return {84, 0.22f, static_cast<int>(t.name.size() % 12)};   // major keys
            if (a.rfind("Öğle", 0) == 0) return {115, 0.5f, -1};
            if (a.rfind("Akşam", 0) == 0) return {110, 0.45f, -1};
            if (a.rfind("Hafta", 0) == 0) return {126, 0.85f, -1};
            if (a.rfind("Gün", 0) == 0) return {120, 0.55f, -1};
            return {};
        };
        return k;
    }
};

bool startsWith(const catalog::Track& t, const char* artistPrefix) {
    return !t.artists.empty() && t.artists[0].name.rfind(artistPrefix, 0) == 0;
}

// How many of the first `n` familiar songs are by artists of a group.
size_t countIn(const List& l, const char* prefix, size_t n) {
    size_t c = 0, seen = 0;
    for (size_t i = 0; i < l.tracks.size() && seen < n; ++i) {
        if (l.fresh[i]) continue;
        ++seen;
        if (startsWith(l.tracks[i], prefix)) ++c;
    }
    return c;
}

std::vector<std::string> ids(const List& l) {
    std::vector<std::string> v;
    for (const auto& t : l.tracks) v.push_back(t.id);
    return v;
}

// Share of a's first `n` songs that b's first `n` hold too.
double overlap(const List& a, const List& b, size_t n) {
    std::set<std::string> sb;
    for (size_t i = 0; i < b.tracks.size() && i < n; ++i) sb.insert(b.tracks[i].id);
    size_t c = 0, total = 0;
    for (size_t i = 0; i < a.tracks.size() && i < n; ++i, ++total)
        if (sb.contains(a.tracks[i].id)) ++c;
    return total ? static_cast<double>(c) / total : 0;
}

// ---- Tests ---------------------------------------------------------------------------------------------------------

void testPeriods() {
    std::printf("periods\n");
    CHECK(listen::weekday(listen::daysFromCivil(2026, 12, 4)) == 4);   // a Friday
    const auto at = [](int d, int h, int mi = 0) { return daylist::periodAt(localAt(2026, 12, d, h, mi)); };
    // Boundaries.
    CHECK(at(4, 5, 59).part == Part::LateNight && at(4, 6).part == Part::Morning);
    CHECK(at(4, 10, 59).part == Part::Morning && at(4, 11).part == Part::Noon);
    CHECK(at(4, 14, 59).part == Part::Noon && at(4, 15).part == Part::Afternoon);
    CHECK(at(4, 17, 59).part == Part::Afternoon && at(4, 18).part == Part::Evening);
    CHECK(at(4, 21, 59).part == Part::Evening && at(4, 22).part == Part::Night);
    CHECK(at(5, 1, 59).part == Part::Night && at(5, 2).part == Part::LateNight);
    // Friday: a weekday morning, a weekend evening and night (Saturday morning follows them).
    const Period friMorning = at(4, 9), friEvening = at(4, 19), friNight = at(4, 23), satEarly = at(5, 1);
    CHECK(!friMorning.weekend && friMorning.weekday == 4);
    CHECK(friEvening.weekend && friEvening.weekday == 4);
    CHECK(friEvening.startLocal == localAt(2026, 12, 4, 18) && friEvening.endLocal == localAt(2026, 12, 4, 22));
    CHECK(friNight.weekend && friNight.part == Part::Night);
    CHECK(satEarly.part == Part::Night && satEarly.day == friNight.day && satEarly.key() == friNight.key());   // still Friday's
    CHECK(satEarly.startLocal == localAt(2026, 12, 4, 22) && satEarly.endLocal == localAt(2026, 12, 5, 2));
    const Period satDawn = at(5, 3);
    CHECK(satDawn.part == Part::LateNight && satDawn.weekday == 5 && satDawn.weekend);
    CHECK(at(6, 10).weekend && at(6, 10).part == Part::Morning);   // Sunday morning
    CHECK(!at(6, 20).weekend);                                     // Sunday evening: work tomorrow
    CHECK(!at(7, 3).weekend && at(7, 3).part == Part::LateNight);  // Monday before dawn
    CHECK(at(3, 23).weekend == false);                             // Thursday night
    CHECK(daylist::sameSlot(at(4, 19), at(5, 20)) && !daylist::sameSlot(at(4, 19), at(3, 19)));
    CHECK(daylist::neighbours(Part::Night, Part::LateNight) && daylist::neighbours(Part::LateNight, Part::Morning));
    CHECK(!daylist::neighbours(Part::Morning, Part::Evening));
    // Keys: round trip, and they grow with time (one per part).
    bool roundTrip = true, growing = true;
    int64_t last = -1;
    for (int64_t t = localAt(2026, 12, 1, 0); t < localAt(2026, 12, 9, 0); t += 1'800) {
        const Period p = daylist::periodAt(t);
        const Period q = daylist::periodOfKey(p.key());
        roundTrip = roundTrip && q.part == p.part && q.day == p.day && q.weekend == p.weekend && q.startLocal == p.startLocal &&
                    q.endLocal == p.endLocal && p.startLocal <= t && t < p.endLocal;
        growing = growing && p.key() >= last && p.key() - last <= 1 + (last < 0 ? p.key() : 0);
        last = p.key();
    }
    CHECK(roundTrip);
    CHECK(growing);
}

void testPicks() {
    std::printf("picks\n");
    i18n::init("tr");
    const int64_t tue = listen::daysFromCivil(2026, 12, 8);
    // Tuesday morning.
    {
        History h(tue);
        const auto l = h.build(unixAt(2026, 12, 8, 8, 30));
        CHECK(l.has_value());
        if (!l) return;
        std::printf("        %s (%zu songs)\n", u8(daylist::title(*l)).c_str(), l->tracks.size());
        CHECK(l->id == "daylist" && l->kind == smart::Kind::Daylist);
        CHECK(l->tracks.size() == smart::kDaylistSongs + daylist::kReserve && l->fresh.size() == l->tracks.size());
        CHECK(countIn(*l, "Sabah", 20) >= 18);   // the head: mornings' songs
        CHECK(countIn(*l, "Sabah", 50) >= 35);
        CHECK(countIn(*l, "Hafta", 65) == 0 && countIn(*l, "Akşam", 65) == 0);   // other parts never come in
        CHECK(l->tags.size() >= 1 && l->tags[0] == "acoustic");                 // lower case
        CHECK(l->mood == static_cast<int>(Mood::Slow));                         // calmer than usual, ~84 BPM
        CHECK(daylist::title(*l) == L"Salı sabahı · acoustic, yavaş");
        CHECK(l->period == daylist::periodAt(localAt(2026, 12, 8, 8, 30)).key());
        bool songs = true, unique = true;
        std::set<std::string> seen;
        std::map<std::string, int> perArtist;
        for (const auto& t : l->tracks) {
            songs = songs && t.id.rfind("podcast:", 0) != 0 && t.id.rfind("radio:", 0) != 0 && t.name != "Always skipped";
            unique = unique && seen.insert(t.id).second;
            ++perArtist[t.artists[0].name];
        }
        CHECK(songs);
        CHECK(unique);
        CHECK(std::all_of(perArtist.begin(), perArtist.end(), [](const auto& p) { return p.second <= static_cast<int>(daylist::kPerArtist); }));
        bool spread = true;
        for (size_t i = 1; i < 40; ++i) spread = spread && l->tracks[i].artists[0].name != l->tracks[i - 1].artists[0].name;
        CHECK(spread);
        CHECK(!l->seedTrackId.empty() && startsWith(l->tracks[0], "Sabah"));
        CHECK(l->streams > 100);   // weekday-morning streams in the last year (three a weekday)
        CHECK(l->number == 0);     // spread over the weekdays: the "why" line names the day type
    }
    // Tuesday lunchtime and evening.
    {
        History h(tue);
        const auto l = h.build(unixAt(2026, 12, 8, 13, 0));
        CHECK(l && countIn(*l, "Öğle", 20) >= 16);   // the rest: all-day favourites (also heard in the afternoons)
        CHECK(l && countIn(*l, "Öğle", 50) >= 25);
        CHECK(l && l->tags == std::vector<std::string>{"pop"});   // not the neighbouring mornings' acoustic
        CHECK(l && l->mood == -1);   // as lively as usual: no mood (the mornings' calm songs further down don't count)
        if (l)
            std::printf("        %s (first 20: %zu lunchtime, %zu all-day, %zu morning)\n", u8(daylist::title(*l)).c_str(),
                        countIn(*l, "Öğle", 20), countIn(*l, "Gün", 20), countIn(*l, "Sabah", 20));
    }
    {
        History h(tue);
        const auto l = h.build(unixAt(2026, 12, 8, 20, 0));
        CHECK(l && countIn(*l, "Akşam", 20) >= 18);
        CHECK(l && !l->tags.empty() && l->tags[0] == "indie");
        CHECK(l && std::find(l->tags.begin(), l->tags.end(), "indie rock") == l->tags.end());   // says the same as "indie"
        if (l) std::printf("        %s\n", u8(daylist::title(*l)).c_str());
    }
    // Friday night: the weekend nights' songs, danceable.
    {
        const int64_t fri = listen::daysFromCivil(2026, 12, 4);
        History h(fri);
        const auto l = h.build(unixAt(2026, 12, 4, 23, 30));
        CHECK(l && countIn(*l, "Hafta", 20) >= 18);
        CHECK(l && !l->tags.empty() && l->tags[0] == "house");
        CHECK(l && l->mood == static_cast<int>(Mood::Danceable));
        CHECK(l && daylist::title(*l) == L"Cuma gecesi · house, dans");
    }
}

void testStability() {
    std::printf("stability\n");
    const int64_t tue = listen::daysFromCivil(2026, 12, 8);
    History h(tue);
    const auto a = h.build(unixAt(2026, 12, 8, 8, 30));
    const auto b = h.build(unixAt(2026, 12, 8, 10, 45));   // the same morning, later
    CHECK(a && b && ids(*a) == ids(*b));
    // A few new plays this morning: nearly the same list.
    History h2(tue);
    for (int i = 0; i < 4; ++i) h2.play(h2.morning[static_cast<size_t>(i * 7)], unixAt(2026, 12, 8, 7, i * 15));
    const auto c = h2.build(unixAt(2026, 12, 8, 8, 30));
    CHECK(a && c && overlap(*a, *c, 50) >= 0.85);
    if (a && c) std::printf("        %.0f %% the same after 4 new plays\n", overlap(*a, *c, 50) * 100);
    // The next part: another list.
    const auto d = h.build(unixAt(2026, 12, 8, 11, 5));
    CHECK(a && d && d->period == a->period + 1 && overlap(*a, *d, 50) < 0.5);
    // The same part the next day: another pick from the same songs.
    const auto e = h.build(unixAt(2026, 12, 9, 8, 30));
    CHECK(a && e && ids(*a) != ids(*e) && countIn(*e, "Sabah", 20) >= 18);
    // Friday 23:30 and Saturday 00:30 are one night: one list.
    History hf(listen::daysFromCivil(2026, 12, 4));
    const auto f1 = hf.build(unixAt(2026, 12, 4, 23, 30));
    const auto f2 = hf.build(unixAt(2026, 12, 5, 0, 30));
    CHECK(f1 && f2 && f1->period == f2->period && ids(*f1) == ids(*f2));
}

void testThin() {
    std::printf("thin\n");
    const int64_t now = unixAt(2026, 12, 8, 8, 30);
    auto make = [&](int songs, int morningSongs, int eveningPlays, int64_t agoDays) {
        History h(0);   // the songs only
        h.in.plays.clear();
        std::vector<uint32_t> ids;
        for (int i = 0; i < songs; ++i) ids.push_back(h.song("Artist " + std::to_string(i % 20), "Thin " + std::to_string(i)));
        const int64_t day = listen::daysFromCivil(2026, 12, 8) - agoDays;
        for (int i = 0; i < morningSongs; ++i) h.play(ids[static_cast<size_t>(i)], (day - 1 - i) * kDay - kOffset + 8 * 3'600);
        for (int i = 0; i < eveningPlays; ++i) h.play(ids[static_cast<size_t>(i % songs)], (day - 1 - i) * kDay - kOffset + 20 * 3'600);
        return h.build(now);
    };
    CHECK(!make(20, 20, 40, 0));       // 20 different songs: too few
    CHECK(!make(60, 0, 120, 0));       // plenty, but nothing in the mornings
    CHECK(!make(40, 14, 80, 0));       // 14 morning streams: just under
    CHECK(make(40, 15, 80, 0));        // 15: shown
    CHECK(!make(60, 30, 120, 400));    // only plays older than a year
    CHECK(!daylist::build({}));        // nothing at all
}

void testExclusions() {
    std::printf("exclusions\n");
    const auto dir = testenv::tempDir() / ("st-daylist-" + std::to_string(testenv::pid()));
    std::filesystem::create_directories(dir);
    blacklist::setStoreFile(dir / "blacklist.json");
    filters::setStoreFile(dir / "content-filters.json");
    snooze::setStoreFile(dir / "snoozed.json");
    const int64_t now = unixAt(2026, 12, 8, 8, 30);
    snooze::setClock([now] { return now; });
    History h(listen::daysFromCivil(2026, 12, 8));
    auto built = h.build(now);
    CHECK(built.has_value());
    if (!built) return;
    List l = *built;
    {
        List shown = l;
        CHECK(daylist::shown(shown) && shown.tracks.size() == smart::kDaylistSongs);
    }
    // A blocked song, a blocked artist, a snoozed song and an explicit song with explicit songs skipped.
    const catalog::Track blockedSong = l.tracks[0], fromBlockedArtist = l.tracks[1], snoozed = l.tracks[2];
    l.tracks[3].explicitContent = true;
    const std::string explicitId = l.tracks[3].id;
    blacklist::setTrackBlocked(blockedSong, true);
    blacklist::setArtistBlocked(fromBlockedArtist.artists[0].id, fromBlockedArtist.artists[0].name, true);
    snooze::snooze(snoozed);
    filters::setPolicy({filters::AiMode::Off, true});
    List shown = l;
    CHECK(daylist::shown(shown));
    CHECK(shown.tracks.size() == smart::kDaylistSongs);   // the reserve moved up
    bool clean = true;
    for (const auto& t : shown.tracks)
        clean = clean && t.id != blockedSong.id && t.id != snoozed.id && t.id != explicitId &&
                t.artists[0].id != fromBlockedArtist.artists[0].id;
    CHECK(clean);
    CHECK(daylist::leftOut(snoozed) && daylist::leftOut(blockedSong) && daylist::leftOut(fromBlockedArtist));
    // Over the snooze: back.
    snooze::unsnooze(snoozed);
    {
        List again = l;
        daylist::shown(again);
        CHECK(std::any_of(again.tracks.begin(), again.tracks.end(), [&](const auto& t) { return t.id == snoozed.id; }));
    }
    // Too few left: hidden.
    List few = l;
    few.tracks.resize(20);
    few.fresh.resize(20);
    for (size_t i = 4; i < 9; ++i) blacklist::setTrackBlocked(few.tracks[i], true);
    CHECK(!daylist::shown(few));   // 20 - 5 blocked - the 3 above (one snooze less) < 15
    blacklist::setTrackBlocked(blockedSong, false);
    blacklist::setArtistBlocked(fromBlockedArtist.artists[0].id, fromBlockedArtist.artists[0].name, false);
    for (size_t i = 4; i < 9; ++i) blacklist::setTrackBlocked(l.tracks[i], false);
    filters::setPolicy({filters::AiMode::Off, false});
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testFresh() {
    std::printf("fresh\n");
    History h(listen::daysFromCivil(2026, 12, 8));
    auto built = h.build(unixAt(2026, 12, 8, 8, 30));
    CHECK(built.has_value());
    if (!built) return;
    List l = *built;
    std::vector<std::wstring> known;
    for (const auto& t : h.in.tracks) known.push_back(ListenStats::keysFor(t).track);
    std::vector<catalog::Track> cands;
    auto cand = [&](const std::string& artist, const std::string& name, const std::string& id) {
        catalog::Track t;
        t.id = id;
        t.name = name;
        t.artists = {{"x-" + artist, artist}};
        cands.push_back(t);
    };
    cand("Akşam 3", "Akşam song 3.1", "spotify:track:known");   // in the history (another part's)
    for (int i = 0; i < 15; ++i) cand("New " + std::to_string(i), "Fresh " + std::to_string(i), "spotify:track:new" + std::to_string(i));
    cand("New 0", "Fresh 0", "spotify:track:dup");             // the same song again
    cand("Pod", "An episode", "podcast:feedfeedfeedfeed");
    catalog::Track gone = cands.back();
    gone.id = "spotify:track:gone";
    gone.name = "Unplayable";
    gone.playable = false;
    cands.push_back(gone);
    const size_t familiar = l.tracks.size();
    daylist::blendFresh(l, cands, known);
    const auto freshCount = static_cast<size_t>(std::count(l.fresh.begin(), l.fresh.end(), true));
    CHECK(freshCount == daylist::kFresh);
    CHECK(l.tracks.size() == familiar + daylist::kFresh && l.fresh.size() == l.tracks.size());
    CHECK(!l.fresh[0] && !l.fresh[1] && !l.fresh[2] && !l.fresh[3] && l.fresh[4] && !l.fresh[5] && l.fresh[9]);
    bool aligned = true, noKnown = true;
    std::set<std::string> names;
    for (size_t i = 0; i < l.tracks.size(); ++i) {
        if (l.fresh[i]) aligned = aligned && l.tracks[i].name.rfind("Fresh ", 0) == 0;
        noKnown = noKnown && l.tracks[i].id != "spotify:track:known" && l.tracks[i].id != "spotify:track:dup" &&
                  l.tracks[i].id.rfind("podcast:", 0) != 0 && l.tracks[i].name != "Unplayable";
        names.insert(l.tracks[i].name);
    }
    CHECK(aligned);
    CHECK(noKnown);
    CHECK(names.size() == l.tracks.size());
    // Shown: 50 songs, 10 of them fresh (one after every four).
    List shown = l;
    CHECK(daylist::shown(shown) && shown.tracks.size() == smart::kDaylistSongs);
    CHECK(std::count(shown.fresh.begin(), shown.fresh.end(), true) == 10);
    // Blended again with the candidates it took: none comes in twice.
    List twice = l;
    daylist::blendFresh(twice, std::vector<catalog::Track>(cands.begin(), cands.begin() + 1 + daylist::kFresh), known);
    CHECK(twice.tracks.size() == l.tracks.size());
    i18n::init("tr");
    CHECK(daylist::why(shown).find(L"10 yeni öneri içerir.") != std::wstring::npos);
}

void testTitles() {
    std::printf("titles\n");
    List l;
    l.id = "daylist";
    l.kind = smart::Kind::Daylist;
    l.period = daylist::periodAt(localAt(2026, 12, 4, 19)).key();   // Friday evening
    l.tags = {"indie"};
    l.mood = static_cast<int>(Mood::Calm);
    List sunday = l;
    sunday.period = daylist::periodAt(localAt(2026, 12, 6, 9)).key();
    sunday.tags = {"acoustic"};
    sunday.mood = static_cast<int>(Mood::Slow);
    List plain = l;
    plain.tags.clear();
    plain.mood = -1;
    List genres = l;
    genres.tags = {"indie", "shoegaze"};
    genres.mood = -1;
    List dawn = plain;
    dawn.period = daylist::periodAt(localAt(2026, 12, 5, 3)).key();   // Saturday before dawn
    List night = plain;
    night.period = daylist::periodAt(localAt(2026, 12, 5, 1)).key();  // still Friday's night
    List habit = plain;
    habit.number = 1;   // mostly Fridays

    i18n::init("tr");
    for (const auto* x : {&l, &sunday, &plain, &genres, &dawn, &night})
        std::printf("        tr  %s\n", u8(daylist::title(*x)).c_str());
    CHECK(daylist::title(l) == L"Cuma akşamı · indie, sakin");
    CHECK(daylist::title(sunday) == L"Pazar sabahı · acoustic, yavaş");
    CHECK(daylist::title(plain) == L"Cuma akşamı");
    CHECK(daylist::title(genres) == L"Cuma akşamı · indie, shoegaze");
    CHECK(daylist::title(dawn) == L"Cumartesi sabaha karşı");
    CHECK(daylist::title(night) == L"Cuma gecesi");
    CHECK(daylist::why(habit) == L"Cuma akşamları dinlediklerinden. Günün her bölümünde yenilenir.");
    CHECK(daylist::why(plain) == L"Hafta sonu akşamları dinlediklerinden. Günün her bölümünde yenilenir.");
    CHECK(daylist::habit(sunday) == L"hafta sonu sabahları");

    i18n::init("en");
    CHECK(daylist::title(l) == L"Friday evening · indie, calm");
    CHECK(daylist::title(sunday) == L"Sunday morning · acoustic, slow");
    CHECK(daylist::title(dawn) == L"Saturday, before dawn");
    CHECK(daylist::why(habit) == L"From what you play on Friday evenings. Refreshes with every part of the day.");
    CHECK(daylist::why(plain) == L"From what you play on weekend evenings. Refreshes with every part of the day.");
    std::printf("        en  %s\n", u8(daylist::title(l)).c_str());

    i18n::init("de");
    CHECK(daylist::title(l) == L"Freitagabend · indie, ruhig");
    CHECK(daylist::title(sunday) == L"Sonntagmorgen · acoustic, langsam");
    CHECK(daylist::why(habit) == L"Aus dem, was du an Freitagabenden hörst. Wird zu jeder Tageszeit neu zusammengestellt.");
    std::printf("        de  %s\n", u8(daylist::title(l)).c_str());

    i18n::init("ja");
    CHECK(daylist::title(l) == L"金曜日の夜 · indie、穏やか");
    CHECK(daylist::why(plain) == L"週末の夜に聴いている曲から。 時間帯ごとに更新されます。");
    std::printf("        ja  %s\n", u8(daylist::title(l)).c_str());

    i18n::init("ru");   // lower-case weekday names: the title starts with a capital
    CHECK(daylist::title(l) == L"Пятница, вечер · indie, спокойно");
    CHECK(daylist::moodName(Mood::Danceable) == L"танцевально");
    std::printf("        ru  %s\n", u8(daylist::title(l)).c_str());
    i18n::init("tr");
}

void testTiming() {
    std::printf("timing\n");
    History h(0);
    h.in.tracks.clear();
    constexpr int kSongs = 20'000, kPlays = 300'000;
    for (int i = 0; i < kSongs; ++i) h.song("Artist" + std::to_string(i % 1500), "Song " + std::to_string(i));
    const int64_t now = unixAt(2026, 12, 8, 20, 0);
    uint64_t x = 88172645463325252ull;
    for (int i = 0; i < kPlays; ++i) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        const uint32_t s = static_cast<uint32_t>(x % 7 == 0 ? x % kSongs : x % 400);   // a popular head + a long tail
        h.play(s, now - static_cast<int64_t>(kPlays - i) * 211, 150'000);
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto l = h.build(now);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("        %zu songs from %d plays in %.0f ms\n", l ? l->tracks.size() : 0, kPlays, ms);
    CHECK(l.has_value());
#ifdef NDEBUG
    CHECK(ms < 1000);
#else
    CHECK(ms < 8000);   // Debug (no optimizations, checked iterators)
#endif
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    testenv::utf8Console();
    testPeriods();
    testPicks();
    testStability();
    testThin();
    testExclusions();
    testFresh();
    testTitles();
    testTiming();
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
