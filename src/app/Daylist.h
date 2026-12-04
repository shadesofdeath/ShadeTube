#pragma once
// Günün listesi ("the daylist"): a playlist for the part of the day the user is in, built on this PC from what they
// play at that time (app/ListenStats). The pure part lives here: the parts of the day, the list for one part, its
// fresh songs, its title and "why" line. The app side (app/SmartListsPage.cpp) builds it with the other "Senin için"
// lists (app/SmartLists, Kind::Daylist, id "daylist"), keeps it for the whole part, rebuilds it when the next part
// begins and draws its cover.
//
// Parts of the day, on the local wall clock: sabah 06-11, öğle 11-15, ikindi 15-18, akşam 18-22, gece 22-02, geç gece
// 02-06. A part belongs to the day it starts on, so Saturday 01:00 is still Friday's gece. Day types: a part is a
// weekend part when the morning it belongs to is a Saturday or a Sunday morning - the day parts of Saturday and Sunday,
// the akşam and gece of Friday and Saturday (a night counts by the morning after it) and the geç gece before Saturday
// and Sunday morning. Sunday evening is a weekday evening.
//
// The list for a part (build()): every stream of the last two years scores its song for the part being built -
//   x 1 when it was heard in the same part, 0.3 in a neighbouring part (none otherwise),
//   x 1 on the same day type, 0.35 on the other one, x 1.25 more on the same weekday in the same part,
//   x its recency (half-life 180 days, never below 0.1);
// and the song's weight is that score x (0.4 + 0.6 x the share of its listening that falls into this part), so songs
// the user plays mainly at this time rank above those they play all day. The 130 heaviest songs form the pool. Their
// leading genres (app/Genres via the caller: the first artist's genres, the most voted first; ranked by their share in
// the part and how much more than overall the part has of them; at most three, each with 15 % of the part and 35 % of
// the first one's score) and their energy (app/Bpm: the analysis' energy mixed
// with the tempo) shape it: a song of a leading genre weighs up to 1.5x, a song of other genres 0.7x; a song whose
// energy is far from the part's typical energy down to 0.6x. Then a weighted pick without replacement (Efraimidis-
// Spirakis on weight^1.5, so the part's own songs lead; every song's random number is a hash of the part's seed and
// the song, so the same history gives the same list and a few new plays change little) of up to 65 songs (50 + a
// reserve for songs the blocklist removes), at most 6 per artist, the same artist rarely twice in a row. Fresh songs (a
// radio of its leading song, fetched by the app) come in one after every four.
//
// Hidden while the history is too thin: fewer than 30 different songs streamed in the last year, fewer than 15
// streams in this part of the day (either day type) in the last year, or fewer than 15 familiar songs to show.
//
// The title: "<weekday> <part>" in the UI language ("Cuma akşamı", "Friday evening", "Freitagabend", "金曜日の夜"),
// then its leading genres and a mood ("Cuma akşamı · indie, sakin"). The mood comes from the 50 songs (weighed like
// the draw, so the part's own songs count most): their energy
// against the user's usual energy (calmer -> sakin / yavaş / hüzünlü, livelier -> hareketli / enerjik / neşeli / dans),
// their keys (minor / major) and tempo, else from the leading genres (ambient -> sakin, house -> dans, metal ->
// enerjik, arabesk -> hüzünlü; ambient / classical / lo-fi on a weekday's day part -> odak). Nothing known: no mood.
//
// Standalone: core + catalog + app/ListenStats + app/SmartLists + app/Genres, and for leftOut() app/ContentFilter +
// app/Blacklist + app/Snooze (tests compile them directly). Pure, except leftOut() / shown() (UI thread).
#include "app/ListenStats.h"
#include "app/SmartLists.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace st::app::daylist {

// geç gece, sabah, öğle, ikindi, akşam, gece: in the order they come from 02:00 on, so Period::key() grows with time.
enum class Part : uint8_t { LateNight, Morning, Noon, Afternoon, Evening, Night };
inline constexpr int kParts = 6;

struct Period {
    Part part = Part::Morning;
    int64_t day = 0;          // local day it belongs to (listen::dayNumber): the day it starts on
    int weekday = 0;          // of `day`: 0 = Monday .. 6 = Sunday
    bool weekend = false;     // the morning it belongs to is a Saturday / Sunday morning
    int64_t startLocal = 0;   // local seconds it began
    int64_t endLocal = 0;     // local seconds the next part begins
    int64_t key() const { return day * kParts + static_cast<int>(part); }   // one number per part of one day
};
// The part of the day at a local time (seconds since 1970-01-01 00:00 of the local wall clock).
Period periodAt(int64_t localSeconds);
Period periodOfKey(int64_t key);   // the part a key() names
// The same part on the same day type (what a daylist built for `a` matches in the history).
bool sameSlot(const Period& a, const Period& b);
bool neighbours(Part a, Part b);   // one after the other (gece and geç gece, geç gece and sabah too)

enum class Mood : int8_t { None = -1, Calm, Slow, Upbeat, Energetic, Melancholic, Cheerful, Danceable, Focus };

// What is known of a song's music (app/Bpm): tempo, energy, key. Zero / -1 = unknown.
struct Sound {
    float bpm = 0;
    float energy = -1;        // 0..1
    int key = -1;             // audio/KeyNotation: 0..11 major, 12..23 minor
};

// Lookups the caller provides (unset = nothing known). Called on the building thread.
struct Known {
    std::function<Sound(const ListenStats::Track&)> sound;
    std::function<std::vector<std::string>(const ListenStats::Track&)> genres;   // the song's genres, the main one first
};

inline constexpr size_t kPool = 130;              // heaviest songs the picks come from
inline constexpr size_t kReserve = 15;            // picks beyond kDaylistSongs, for songs the blocklist removes
inline constexpr size_t kPerArtist = 6;           // songs of one artist at most
inline constexpr size_t kFresh = 12;              // fresh songs blended in at most
inline constexpr size_t kMinHistorySongs = 30;    // different songs streamed in the last year
inline constexpr int kMinPartStreams = 15;        // streams in this part of the day (either day type) in the last year

// The daylist for the part of the day at `in.now` (`in.clock`'s wall clock), or nothing while the history is too thin.
// Its songs are not filtered by the blocklist: the caller does that, then smart::trim().
std::optional<smart::List> build(const smart::Input& in, const Known& known = {});

// Blends up to kFresh `candidates` into the daylist like smart::mixFresh (songs the history doesn't know, no
// duplicates), one after every four familiar songs, in an order seeded by the part.
void blendFresh(smart::List& list, const std::vector<catalog::Track>& candidates, const std::vector<std::wstring>& knownKeys);

// A song the daylist leaves out when it is shown: the kara liste and the content filters (app/ContentFilter's
// keepOutOfPicks, as every automatic pick) and snoozed songs (app/Snooze, "30 gün ertele"). Their state: UI thread.
bool leftOut(const catalog::Track& t);
// The daylist as shown: without the leftOut() songs (the reserve moves up), capped at kDaylistSongs; false when fewer
// than kDaylistMinFamiliar familiar songs remain (hidden).
bool shown(smart::List& list);

// ---- Texts (the UI language) ---------------------------------------------------------------------------------------
std::wstring partName(const Period& p);          // "Cuma akşamı", "Friday evening", "Freitagabend" (first letter capital)
std::wstring moodName(Mood m);                   // "sakin", "calm"; "" for None
std::wstring title(const smart::List& l);        // "Cuma akşamı · indie, sakin"; just the part when nothing is known
std::wstring habit(const smart::List& l);        // "Cuma akşamları" / "hafta sonu akşamları"
std::wstring why(const smart::List& l);          // "Cuma akşamları dinlediklerinden. ..." (capitalized)

} // namespace st::app::daylist
