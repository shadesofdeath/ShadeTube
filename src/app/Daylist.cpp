#include "app/Daylist.h"

#include "app/ContentFilter.h"
#include "app/Genres.h"
#include "app/Snooze.h"
#include "core/I18n.h"
#include "core/Utf.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace st::app::daylist {

namespace {

constexpr int64_t kDay = 86'400;
constexpr int64_t kHour = 3'600;
constexpr int64_t kWindowDays = 730;      // streams of the last two years score
constexpr int64_t kRecentDays = 365;      // the thin-history checks look at the last year
constexpr double kHalfLifeDays = 180;
constexpr double kMinRecency = 0.1;
constexpr double kNeighbourPart = 0.3;
constexpr double kPickSharpness = 1.5;    // the draw weighs songs by weight^1.5: this part's own songs lead the list
constexpr double kOtherDayType = 0.35;
constexpr double kSameWeekday = 1.25;
constexpr size_t kBaseline = 500;         // the user's usual genres / energy: their 500 most played songs (recency weighted)
constexpr size_t kGenresPerSong = 4;
constexpr double kGenreRank[kGenresPerSong] = {1.0, 0.6, 0.4, 0.3};   // a song's main genre counts most
constexpr double kLeadingShare = 0.15;    // a leading genre: at least this share of the pool's (genre-known) weight
constexpr size_t kLeading = 3;            // leading genres that shape the picks
constexpr double kLeadingRelative = 0.35; // ... and score at least this much of the first one's (not a neighbour's leftovers)
constexpr size_t kMinGenreSongs = 5;      // pool songs with known genres for a genre profile...
constexpr double kMinGenreCover = 0.25;   // ...holding at least this share of its weight
constexpr size_t kMinEnergies = 6;        // the same for the energy profile
constexpr double kMinEnergyCover = 0.2;
constexpr double kEnergyWidth = 0.2;      // energy distance that costs a song most of its energy bonus
constexpr size_t kMinMoodSongs = 8;       // known values among the picks for a mood from their energy / keys / tempo
constexpr double kMoodDelta = 0.06;       // picks this much calmer / livelier than the user's usual
constexpr int kMinDayStreams = 10;        // the "why" line names the weekday: at least this many streams on it...
constexpr double kDayShare = 0.6;         // ...and this share of the part's streams on its day type
constexpr size_t kFreshEvery = 4;         // one fresh song after every four familiar ones

constexpr int kPartStart[kParts] = {2, 6, 11, 15, 18, 22};   // hour each part begins
constexpr int kPartHours[kParts] = {4, 5, 4, 3, 4, 4};

bool notASong(const std::string& id) { return id.rfind("podcast:", 0) == 0 || id.rfind("radio:", 0) == 0; }

void fill(Period& p) {
    const int i = static_cast<int>(p.part);
    p.weekday = listen::weekday(p.day);
    p.startLocal = p.day * kDay + kPartStart[i] * kHour;
    p.endLocal = p.startLocal + kPartHours[i] * kHour;
    // A night counts by the morning after it: Friday evening and night lead to a Saturday morning.
    const bool beforeMorning = p.part == Part::Evening || p.part == Part::Night;
    p.weekend = listen::weekday(p.day + (beforeMorning ? 1 : 0)) >= 5;
}

uint64_t fnv(std::string_view s, uint64_t h = 1469598103934665603ull) {
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t mix64(uint64_t x) {   // splitmix64's finalizer
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

double unit(uint64_t h) { return (static_cast<double>(h >> 11) + 0.5) * (1.0 / 9007199254740992.0); }   // (0, 1)

// A song's energy for the profile (0..1, -1 unknown): the analysis' mixed with the tempo, else the tempo's - the same
// mix Akıllı sırala uses (app/SmartOrder::energyOf).
float energyOf(const Sound& s) {
    const float eb = s.bpm > 0 ? std::clamp((s.bpm - 70.f) / 110.f, 0.f, 1.f) : -1.f;
    if (s.energy >= 0 && eb >= 0) return 0.8f * std::clamp(s.energy, 0.f, 1.f) + 0.2f * eb;
    if (s.energy >= 0) return std::clamp(s.energy, 0.f, 1.f);
    return eb;
}

// " indie rock " holds the word "indie" (whole words of a genre key).
bool hasWord(const std::string& genreKey, std::string_view word) {
    const std::string padded = " " + genreKey + " ";
    return padded.find(" " + std::string(word) + " ") != std::string::npos;
}

bool anyWord(const std::string& genreKey, std::initializer_list<std::string_view> words) {
    for (const auto w : words)
        if (hasWord(genreKey, w)) return true;
    return false;
}

// What a leading genre says about the mood (None: nothing). `focusTime`: a weekday's day part.
Mood genreMood(const std::string& k, bool focusTime) {
    if (anyWord(k, {"dance", "house", "techno", "edm", "disco", "electro", "trance", "drum and bass", "dnb", "eurodance",
                    "dancehall", "reggaeton", "hardstyle", "garage", "afrobeats", "club"}))
        return Mood::Danceable;
    if (anyWord(k, {"metal", "punk", "hardcore", "hard rock", "grunge", "thrash", "metalcore"})) return Mood::Energetic;
    if (anyWord(k, {"arabesk", "sad", "emo", "darkwave", "doom", "fado", "slowcore"})) return Mood::Melancholic;
    if (anyWord(k, {"classical", "piano", "instrumental", "post rock", "soundtrack", "minimal", "neoclassical", "study"}))
        return focusTime ? Mood::Focus : Mood::Calm;
    if (anyWord(k, {"ambient", "lo fi", "lofi"})) return focusTime ? Mood::Focus : Mood::Calm;
    if (anyWord(k, {"acoustic", "chill", "chillout", "chillwave", "downtempo", "new age", "easy listening", "bossa nova",
                    "sleep", "meditation", "dream pop", "singer songwriter"}))
        return Mood::Calm;
    if (anyWord(k, {"funk", "ska", "swing"})) return Mood::Upbeat;
    return Mood::None;
}

// Genre labels go into the title in lower case ("Indie Rock" -> "indie rock"); letters outside ASCII stay as they are
// (no locale's casing rules: "Indie" must not become "ındie" in Turkish).
std::string lowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool isMbid(const std::string& id) {
    return id.size() == 36 && id[8] == '-' && id[13] == '-' && id[18] == '-' && id[23] == '-';
}

// A song a catalog can make a radio of (Spotify, YouTube Music).
bool radioSeed(const std::string& id) {
    return id.rfind("spotify:track:", 0) == 0 || (id.rfind("yt:", 0) == 0 && id.size() == 14);
}

std::wstring capitalized(std::wstring s) {
    if (!s.empty()) s = toUpperTr(s.substr(0, 1)) + s.substr(1);
    return s;
}

std::wstring weekdayOf(const Period& p) { return i18n::weekdayName((p.weekday + 1) % 7); }   // its 0 = Sunday

} // namespace

// ---- Parts of the day -------------------------------------------------------------------------------------------------

Period periodAt(int64_t localSeconds) {
    const int64_t date = listen::dayNumber(localSeconds);
    const int hour = static_cast<int>((localSeconds - date * kDay) / kHour);
    Period p;
    p.day = date;
    if (hour < 2) {
        p.part = Part::Night;   // the night that began yesterday at 22:00
        p.day = date - 1;
    } else if (hour < 6) {
        p.part = Part::LateNight;
    } else if (hour < 11) {
        p.part = Part::Morning;
    } else if (hour < 15) {
        p.part = Part::Noon;
    } else if (hour < 18) {
        p.part = Part::Afternoon;
    } else if (hour < 22) {
        p.part = Part::Evening;
    } else {
        p.part = Part::Night;
    }
    fill(p);
    return p;
}

Period periodOfKey(int64_t key) {
    Period p;
    p.day = key >= 0 ? key / kParts : -((-key + kParts - 1) / kParts);
    p.part = static_cast<Part>(key - p.day * kParts);
    fill(p);
    return p;
}

bool sameSlot(const Period& a, const Period& b) { return a.part == b.part && a.weekend == b.weekend; }

bool neighbours(Part a, Part b) {
    const int d = std::abs(static_cast<int>(a) - static_cast<int>(b));
    return d == 1 || d == kParts - 1;
}

// ---- The list -----------------------------------------------------------------------------------------------------

std::optional<smart::List> build(const smart::Input& in, const Known& known) {
    const auto local = [&in](int64_t unix) { return in.clock ? in.clock(unix) : unix; };
    const int64_t now = in.now;
    const Period cur = periodAt(local(now));
    const size_t n = in.tracks.size();

    // --- Every stream scores its song for this part (plays are oldest first: walk back from the newest).
    std::vector<double> slot(n, 0.0), total(n, 0.0);
    std::vector<uint8_t> lastYear(n, 0);
    int partStreamsAny = 0, partStreams = 0, dayStreams = 0;
    for (auto it = in.plays.rbegin(); it != in.plays.rend(); ++it) {
        const auto& p = *it;
        const int64_t age = std::max<int64_t>(0, now - p.startedAt);
        if (age > kWindowDays * kDay) break;
        if (p.track >= n) continue;
        const auto& t = in.tracks[p.track];
        if (t.name.empty() || notASong(t.id) || !listen::counts(p.listenedMs, t.durationMs)) continue;
        const Period pp = periodAt(local(p.startedAt));
        const double recency = std::max(kMinRecency, std::exp2(-static_cast<double>(age) / (kHalfLifeDays * kDay)));
        total[p.track] += recency;
        double affinity = pp.part == cur.part ? 1.0 : neighbours(pp.part, cur.part) ? kNeighbourPart : 0.0;
        if (affinity > 0) {
            if (pp.weekend != cur.weekend) affinity *= kOtherDayType;
            else if (pp.part == cur.part && pp.weekday == cur.weekday) affinity *= kSameWeekday;
            slot[p.track] += affinity * recency;
        }
        if (age <= kRecentDays * kDay) {
            lastYear[p.track] = 1;
            if (pp.part == cur.part) {
                ++partStreamsAny;
                if (pp.weekend == cur.weekend) {
                    ++partStreams;
                    if (pp.weekday == cur.weekday) ++dayStreams;
                }
            }
        }
    }
    const auto distinct = static_cast<size_t>(std::count(lastYear.begin(), lastYear.end(), uint8_t{1}));
    if (distinct < kMinHistorySongs || partStreamsAny < kMinPartStreams) return std::nullopt;   // too thin

    // Song identities (folded title + first artist, ListenStats' grouping) of the songs looked at: ties, seeds, artists.
    std::unordered_map<uint32_t, std::string> keyCache;
    std::unordered_map<uint32_t, std::wstring> artistCache;
    auto keyOf = [&](uint32_t i) -> const std::string& {
        auto [it, added] = keyCache.try_emplace(i);
        if (added) {
            const auto k = ListenStats::keysFor(in.tracks[i]);
            it->second = toUtf8(k.track);
            artistCache[i] = k.firstArtist;
        }
        return it->second;
    };
    auto artistOf = [&](uint32_t i) -> const std::wstring& {
        keyOf(i);
        return artistCache[i];
    };

    // --- The pool: the songs heaviest for this part, the ones heard mostly now ahead of those heard all day.
    std::vector<double> weight(n, 0.0);
    std::vector<uint32_t> pool;
    for (uint32_t i = 0; i < n; ++i) {
        if (slot[i] <= 0) continue;
        weight[i] = slot[i] * (0.4 + 0.6 * std::min(1.0, slot[i] / std::max(total[i], 1e-9)));
        pool.push_back(i);
    }
    auto heavier = [&](const std::vector<double>& w) {
        return [&keyOf, p = &w](uint32_t a, uint32_t b) {
            const auto& v = *p;
            return v[a] != v[b] ? v[a] > v[b] : keyOf(a) < keyOf(b);
        };
    };
    const size_t poolSize = std::min(pool.size(), kPool);
    std::partial_sort(pool.begin(), pool.begin() + static_cast<ptrdiff_t>(poolSize), pool.end(), heavier(weight));
    pool.resize(poolSize);
    if (pool.size() < smart::kDaylistMinFamiliar) return std::nullopt;

    // The user's usual: their most played songs overall (recency weighted).
    std::vector<uint32_t> baseline;
    for (uint32_t i = 0; i < n; ++i)
        if (total[i] > 0) baseline.push_back(i);
    const size_t baseSize = std::min(baseline.size(), kBaseline);
    std::partial_sort(baseline.begin(), baseline.begin() + static_cast<ptrdiff_t>(baseSize), baseline.end(), heavier(total));
    baseline.resize(baseSize);

    // What is known of the songs (asked once each).
    std::unordered_map<uint32_t, std::vector<std::pair<std::string, std::string>>> genreCache;   // (key, spelling)
    auto genresOf = [&](uint32_t i) -> const std::vector<std::pair<std::string, std::string>>& {
        auto [it, added] = genreCache.try_emplace(i);
        if (added && known.genres) {
            for (const auto& g : known.genres(in.tracks[i])) {
                if (it->second.size() >= kGenresPerSong) break;
                std::string k = genres::key(g);
                if (k.empty() || std::any_of(it->second.begin(), it->second.end(), [&](const auto& x) { return x.first == k; }))
                    continue;
                it->second.emplace_back(std::move(k), g);
            }
        }
        return it->second;
    };
    std::unordered_map<uint32_t, Sound> soundCache;
    auto soundOf = [&](uint32_t i) -> const Sound& {
        auto [it, added] = soundCache.try_emplace(i);
        if (added && known.sound) it->second = known.sound(in.tracks[i]);
        return it->second;
    };

    // --- The part's genres: their share of the pool's weight, ranked up when the part has more of them than usual.
    struct GenreAcc {
        double slot = 0, all = 0;
        std::unordered_map<std::string, double> spellings;
    };
    std::unordered_map<std::string, GenreAcc> genreAcc;
    double poolWeight = 0, poolGenreWeight = 0, baseGenreWeight = 0;
    size_t poolGenreSongs = 0;
    for (const uint32_t i : pool) {
        poolWeight += weight[i];
        const auto& gs = genresOf(i);
        if (gs.empty()) continue;
        ++poolGenreSongs;
        poolGenreWeight += weight[i];
        for (size_t r = 0; r < gs.size(); ++r) {
            auto& a = genreAcc[gs[r].first];
            a.slot += weight[i] * kGenreRank[r];
            a.spellings[gs[r].second] += weight[i] * kGenreRank[r];
        }
    }
    for (const uint32_t i : baseline) {
        const auto& gs = genresOf(i);
        if (gs.empty()) continue;
        baseGenreWeight += total[i];
        for (size_t r = 0; r < gs.size(); ++r) genreAcc[gs[r].first].all += total[i] * kGenreRank[r];
    }
    struct Leading {
        std::string key, label;
        double score = 0;
    };
    std::vector<Leading> leading;
    if (poolGenreSongs >= kMinGenreSongs && poolGenreWeight >= kMinGenreCover * poolWeight) {
        std::vector<Leading> ranked;
        for (const auto& [k, a] : genreAcc) {
            const double share = a.slot / poolGenreWeight;
            if (share < kLeadingShare) continue;
            const double usual = baseGenreWeight > 0 ? a.all / baseGenreWeight : share;
            const double lift = std::clamp(share / std::max(usual, 0.02), 0.5, 3.0);
            std::string label;
            double best = -1;
            for (const auto& [spelling, w] : a.spellings)
                if (w > best || (w == best && spelling < label)) {
                    best = w;
                    label = spelling;
                }
            ranked.push_back({k, lowerAscii(label), share * std::sqrt(lift)});
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const Leading& a, const Leading& b) { return a.score != b.score ? a.score > b.score : a.key < b.key; });
        for (auto& g : ranked) {
            if (leading.size() >= kLeading) break;
            // "indie" and "indie rock" say the same thing: the higher ranked one stays.
            const bool overlaps = std::any_of(leading.begin(), leading.end(), [&](const Leading& l) {
                return hasWord(g.key, l.key) || hasWord(l.key, g.key);
            });
            const bool strong = leading.empty() || g.score >= kLeadingRelative * leading.front().score;
            if (!overlaps && strong) leading.push_back(std::move(g));
        }
    }
    std::unordered_map<std::string, double> leadingScore;
    for (const auto& g : leading) leadingScore[g.key] = g.score / leading.front().score;

    // --- The part's energy and the user's usual one.
    auto meanEnergy = [&](const std::vector<uint32_t>& songs, const std::vector<double>& w, size_t& count, double& cover) {
        double sum = 0, sw = 0, all = 0;
        count = 0;
        for (const uint32_t i : songs) {
            all += w[i];
            const float e = energyOf(soundOf(i));
            if (e < 0) continue;
            sum += w[i] * e;
            sw += w[i];
            ++count;
        }
        cover = all > 0 ? sw / all : 0;
        return sw > 0 ? sum / sw : -1.0;
    };
    size_t poolEnergies = 0, baseEnergies = 0;
    double poolCover = 0, baseCover = 0;
    double partEnergy = meanEnergy(pool, weight, poolEnergies, poolCover);
    if (poolEnergies < kMinEnergies || poolCover < kMinEnergyCover) partEnergy = -1;
    double usualEnergy = meanEnergy(baseline, total, baseEnergies, baseCover);
    if (baseEnergies < 2 * kMinEnergies) usualEnergy = -1;

    // --- Shaped: songs of the leading genres and near the part's energy weigh more.
    std::vector<double> shaped(n, 0.0);
    for (const uint32_t i : pool) {
        double f = weight[i];
        if (!leading.empty()) {
            const auto& gs = genresOf(i);
            if (!gs.empty()) {
                double best = 0;
                for (const auto& g : gs)
                    if (const auto it = leadingScore.find(g.first); it != leadingScore.end()) best = std::max(best, it->second);
                f *= 0.7 + 0.8 * best;
            }
        }
        if (partEnergy >= 0) {
            const float e = energyOf(soundOf(i));
            if (e >= 0) {
                const double d = (e - partEnergy) / kEnergyWidth;
                f *= 0.6 + 0.8 * std::exp(-d * d);
            }
        }
        shaped[i] = f;
    }

    // --- The picks: a weighted draw without replacement; each song's random number depends only on the part and the
    // song, so a history that gained a few plays still gives nearly the same list.
    const uint64_t seed = smart::seedFor("daylist", cur.key());
    std::vector<std::pair<double, uint32_t>> keyed;
    keyed.reserve(pool.size());
    for (const uint32_t i : pool)
        keyed.emplace_back(std::log(unit(mix64(seed ^ fnv(keyOf(i))))) / std::pow(std::max(shaped[i], 1e-9), kPickSharpness), i);
    std::sort(keyed.begin(), keyed.end(), [&](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : keyOf(a.second) < keyOf(b.second);
    });
    std::vector<uint32_t> picks;
    std::unordered_map<std::wstring, size_t> perArtist;
    for (const auto& [k, i] : keyed) {
        if (picks.size() >= smart::kDaylistSongs + kReserve) break;
        if (perArtist[artistOf(i)] >= kPerArtist) continue;
        ++perArtist[artistOf(i)];
        picks.push_back(i);
    }
    if (picks.size() < smart::kDaylistMinFamiliar) return std::nullopt;
    // The same artist rarely twice in a row (a greedy pass; the order otherwise kept).
    for (size_t i = 1; i < picks.size(); ++i) {
        if (artistOf(picks[i]) != artistOf(picks[i - 1])) continue;
        for (size_t j = i + 1; j < picks.size(); ++j)
            if (artistOf(picks[j]) != artistOf(picks[i - 1])) {
                std::swap(picks[i], picks[j]);
                break;
            }
    }

    // --- The mood of the list: its songs (not the reserve), weighed like the draw, so the songs that make the part
    // set it rather than the neighbouring parts' ones further down.
    Mood mood = Mood::None;
    {
        double sum = 0, sumW = 0, keyW = 0, minorW = 0;
        size_t energies = 0, keys = 0;
        std::vector<float> bpms;
        for (size_t p = 0; p < picks.size() && p < smart::kDaylistSongs; ++p) {
            const uint32_t i = picks[p];
            const double w = std::pow(std::max(shaped[i], 1e-9), kPickSharpness);
            const Sound& s = soundOf(i);
            if (const float e = energyOf(s); e >= 0) {
                sum += w * e;
                sumW += w;
                ++energies;
            }
            if (s.key >= 0 && s.key < 24) {
                ++keys;
                keyW += w;
                if (s.key >= 12) minorW += w;
            }
            if (s.bpm > 0) bpms.push_back(s.bpm);
        }
        const bool focusTime = !cur.weekend && (cur.part == Part::Morning || cur.part == Part::Noon || cur.part == Part::Afternoon);
        Mood hint = Mood::None;
        for (const auto& g : leading)
            if (hint == Mood::None) hint = genreMood(g.key, focusTime);
        const double minorShare = keys >= kMinMoodSongs && keyW > 0 ? minorW / keyW : -1;
        float medianBpm = 0;
        if (bpms.size() >= kMinMoodSongs) {
            std::nth_element(bpms.begin(), bpms.begin() + static_cast<ptrdiff_t>(bpms.size() / 2), bpms.end());
            medianBpm = bpms[bpms.size() / 2];
        }
        const double rel = energies >= kMinMoodSongs && usualEnergy >= 0 && sumW > 0 ? sum / sumW - usualEnergy : 0;
        if (energies >= kMinMoodSongs && usualEnergy >= 0 && rel <= -kMoodDelta) {
            if (hint == Mood::Melancholic || minorShare >= 0.6) mood = Mood::Melancholic;
            else if (hint == Mood::Focus) mood = Mood::Focus;
            else if (medianBpm > 0 && medianBpm < 95) mood = Mood::Slow;
            else mood = Mood::Calm;
        } else if (energies >= kMinMoodSongs && usualEnergy >= 0 && rel >= kMoodDelta) {
            if (hint == Mood::Danceable) mood = Mood::Danceable;
            else if (hint == Mood::Energetic || rel >= 0.15) mood = Mood::Energetic;
            else if (minorShare >= 0 && minorShare <= 0.35) mood = Mood::Cheerful;
            else mood = Mood::Upbeat;
        } else if (hint != Mood::None) {
            mood = hint;
        } else if (medianBpm > 0 && medianBpm < 92) {
            mood = Mood::Slow;
        } else if (medianBpm > 128) {
            mood = Mood::Upbeat;
        }
    }

    // --- The list.
    smart::List l;
    l.id = "daylist";
    l.kind = smart::Kind::Daylist;
    l.day = listen::dayNumber(local(now));
    l.period = cur.key();
    l.streams = partStreams;
    l.number = dayStreams >= kMinDayStreams && dayStreams >= kDayShare * partStreams ? 1 : 0;
    l.mood = static_cast<int>(mood);
    for (size_t i = 0; i < leading.size() && l.tags.size() < 2; ++i) l.tags.push_back(leading[i].label);
    for (const uint32_t i : picks) {
        l.tracks.push_back(ListenStats::toCatalog(in.tracks[i]));
        l.fresh.push_back(false);
    }
    // Seeds for the fresh songs: the most characteristic song a catalog makes a radio of, and an MBID artist among
    // the leading songs (ListenBrainz), else the leading song itself.
    std::vector<uint32_t> byWeight = picks;
    std::sort(byWeight.begin(), byWeight.end(), heavier(shaped));
    if (byWeight.size() > 10) byWeight.resize(10);
    l.seedTrackId = in.tracks[byWeight[0]].id;
    for (const uint32_t i : byWeight)
        if (radioSeed(in.tracks[i].id)) {
            l.seedTrackId = in.tracks[i].id;
            break;
        }
    if (!in.tracks[byWeight[0]].artists.empty()) l.seedArtistId = in.tracks[byWeight[0]].artists[0].id;
    for (const uint32_t i : byWeight)
        if (!in.tracks[i].artists.empty() && isMbid(in.tracks[i].artists[0].id)) {
            l.seedArtistId = in.tracks[i].artists[0].id;
            break;
        }
    return l;
}

void blendFresh(smart::List& list, const std::vector<catalog::Track>& candidates, const std::vector<std::wstring>& knownKeys) {
    std::unordered_set<std::wstring> known(knownKeys.begin(), knownKeys.end());
    for (const auto& t : list.tracks) known.insert(smart::songKey(t));
    std::vector<catalog::Track> fresh;
    for (const auto& c : candidates) {
        if (fresh.size() >= kFresh) break;
        if (c.name.empty() || !c.playable || notASong(c.id)) continue;
        if (!known.insert(smart::songKey(c)).second) continue;
        fresh.push_back(c);
    }
    if (fresh.empty()) return;
    std::mt19937_64 rng(smart::seedFor("daylist#fresh", list.period));
    for (size_t i = fresh.size(); i > 1; --i) std::swap(fresh[i - 1], fresh[std::uniform_int_distribution<size_t>(0, i - 1)(rng)]);
    std::vector<catalog::Track> tracks;
    std::vector<bool> flags;
    size_t f = 0, familiar = 0;
    for (size_t i = 0; i < list.tracks.size(); ++i) {
        const bool isFresh = i < list.fresh.size() && list.fresh[i];
        tracks.push_back(std::move(list.tracks[i]));
        flags.push_back(isFresh);
        if (!isFresh && ++familiar % kFreshEvery == 0 && f < fresh.size()) {
            tracks.push_back(fresh[f++]);
            flags.push_back(true);
        }
    }
    while (f < fresh.size() && tracks.size() < smart::kDaylistSongs) {
        tracks.push_back(fresh[f++]);
        flags.push_back(true);
    }
    list.tracks = std::move(tracks);
    list.fresh = std::move(flags);
}

bool leftOut(const catalog::Track& t) { return filters::keepOutOfPicks(t) || snooze::isSnoozed(t); }

bool shown(smart::List& list) { return smart::dropOut(list, leftOut); }

// ---- Texts ----------------------------------------------------------------------------------------------------------

std::wstring partName(const Period& p) {
    const wchar_t* pattern = L"{}";
    switch (p.part) {
    case Part::Morning: pattern = tr(L"{} sabahı"); break;
    case Part::Noon: pattern = tr(L"{} öğlesi"); break;
    case Part::Afternoon: pattern = tr(L"{} ikindisi"); break;
    case Part::Evening: pattern = tr(L"{} akşamı"); break;
    case Part::Night: pattern = tr(L"{} gecesi"); break;
    case Part::LateNight: pattern = tr(L"{} sabaha karşı"); break;
    }
    return capitalized(i18n::format(pattern, {weekdayOf(p)}));
}

std::wstring moodName(Mood m) {
    switch (m) {
    case Mood::None: return {};
    case Mood::Calm: return tr(L"sakin");
    case Mood::Slow: return tr(L"yavaş");
    case Mood::Upbeat: return tr(L"hareketli");
    case Mood::Energetic: return tr(L"enerjik");
    case Mood::Melancholic: return tr(L"hüzünlü");
    case Mood::Cheerful: return tr(L"neşeli");
    case Mood::Danceable: return tr(L"dans");
    case Mood::Focus: return tr(L"odak");
    }
    return {};
}

std::wstring title(const smart::List& l) {
    const std::wstring part = partName(periodOfKey(l.period));
    const Mood mood = l.mood >= 0 && l.mood <= static_cast<int>(Mood::Focus) ? static_cast<Mood>(l.mood) : Mood::None;
    // Two words after the part: a genre and the mood, or two genres.
    std::vector<std::wstring> words;
    for (size_t i = 0; i < l.tags.size() && words.size() < (mood == Mood::None ? 2u : 1u); ++i) words.push_back(toWide(l.tags[i]));
    if (mood != Mood::None) words.push_back(moodName(mood));
    if (words.empty()) return part;
    std::wstring joined = words[0];
    for (size_t i = 1; i < words.size(); ++i) joined = i18n::format(tr(L"{}, {}"), {joined, words[i]});
    return i18n::format(tr(L"{} · {}"), {part, joined});
}

std::wstring habit(const smart::List& l) {
    const Period p = periodOfKey(l.period);
    if (l.number == 1) {
        const wchar_t* pattern = L"{}";
        switch (p.part) {
        case Part::Morning: pattern = tr(L"{} sabahları"); break;
        case Part::Noon: pattern = tr(L"{} öğleleri"); break;
        case Part::Afternoon: pattern = tr(L"{} ikindileri"); break;
        case Part::Evening: pattern = tr(L"{} akşamları"); break;
        case Part::Night: pattern = tr(L"{} geceleri"); break;
        case Part::LateNight: pattern = tr(L"{} gün ağarırken"); break;
        }
        return i18n::format(pattern, {weekdayOf(p)});
    }
    switch (p.part) {
    case Part::Morning: return p.weekend ? tr(L"hafta sonu sabahları") : tr(L"hafta içi sabahları");
    case Part::Noon: return p.weekend ? tr(L"hafta sonu öğleleri") : tr(L"hafta içi öğleleri");
    case Part::Afternoon: return p.weekend ? tr(L"hafta sonu ikindileri") : tr(L"hafta içi ikindileri");
    case Part::Evening: return p.weekend ? tr(L"hafta sonu akşamları") : tr(L"hafta içi akşamları");
    case Part::Night: return p.weekend ? tr(L"hafta sonu geceleri") : tr(L"hafta içi geceleri");
    case Part::LateNight: return p.weekend ? tr(L"hafta sonu gün ağarırken") : tr(L"hafta içi gün ağarırken");
    }
    return {};
}

std::wstring why(const smart::List& l) {
    std::wstring s = i18n::format(tr(L"{} dinlediklerinden."), {habit(l)});
    if (const auto fresh = std::count(l.fresh.begin(), l.fresh.end(), true); fresh > 0)
        s += L" " + i18n::plural(L"{} yeni öneri içerir.", fresh);
    s += L" ";
    s += tr(L"Günün her bölümünde yenilenir.");
    return capitalized(s);
}

} // namespace st::app::daylist
