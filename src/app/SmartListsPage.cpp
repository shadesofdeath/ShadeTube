// "Senin için listeler": the app side of app/SmartLists (see SmartListsPage.h) — the build schedule, the fresh songs
// of the daily mixes, the cache file, the generated covers, the Library / Home rows and the list page.
#include "app/SmartListsPage.h"

#include "app/Accounts.h"
#include "app/Blacklist.h"
#include "app/Bpm.h"
#include "app/ContentFilter.h"
#include "app/Blends.h"
#include "app/CollapsingHeader.h"
#include "app/Daylist.h"
#include "app/GenreLookup.h"
#include "app/PageWidgets.h"
#include "app/Pages.h"
#include "app/RuleListsPage.h"
#include "app/Snooze.h"
#include "app/Source.h"
#include "core/Dispatcher.h"
#include "core/Env.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Paths.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "musicbrainz/MusicBrainz.h"
#include "player/Player.h"
#include "spotify/Session.h"
#include "spotify/SpotifyApi.h"
#include "ui/Popups.h"
#include "ui/Window.h"
#include "ytmusic/YtMusic.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
#include "app/WinCompat_linux.h"
#endif

namespace st::app {

using gfx::accent;
using gfx::colors;
using ui::Button;
using ui::ButtonKind;
using catalog::Image;
using catalog::Track;
namespace type = gfx::type;
using json = nlohmann::json;

namespace smart {

namespace {

constexpr int64_t kRebuildAfterMs = 20 * 60 * 1000;   // the history changed: rebuild at most this often
constexpr int kLikedPages = 5;                        // Spotify's liked songs: the newest 5 x 100
constexpr size_t kCoverLookups = 16;                  // artwork lookups per build for the covers
constexpr size_t kDaylistGenreLookups = 12;           // the daylist's artists queued for a genre lookup per build
constexpr int64_t kPeriodRecheckMs = 60 * 1000;       // a build for a new part of the day that didn't land: tried again
constexpr int kCacheVersion = 1;

// The active Spotify account's (app/Accounts). Read on the UI thread: workers get the path.
std::filesystem::path cacheFile() { return accounts::file(L"smart-lists.json"); }

struct State {
    bool wired = false;
    bool cacheTried = false;
    bool cacheLoading = false;
    bool building = false;
    std::vector<List> raw;             // as built (no blocklist)
    std::vector<List> shown;           // blocklist applied
    int64_t builtDay = -1;
    int64_t builtPeriod = -1;          // the part of the day of the build (daylist::Period::key())
    int64_t periodCheckAfterMs = 0;    // housekeeping: the next look for a new part of the day (steadyMs())
    bool daylistWhole = false;         // the daylist was built knowing the genres and the BPM store (else again once known)
    std::string builtUser;             // Spotify user id of the build ("" = logged out)
    size_t builtPlays = 0;             // history size at the build (change detection)
    int64_t builtAtMs = 0;             // steadyMs()
    bool builtOnce = false;            // a build or the cache has landed (else: still loading)
    // Kept for the day: Spotify's liked songs and the fresh songs of each mix lead.
    std::vector<Track> liked;
    int64_t likedDay = -1;
    std::string likedUser;
    std::unordered_map<std::string, std::vector<Track>> fresh;
    int64_t freshDay = -1;
    std::string freshUser;
    bool notifyPosted = false;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
    Lifetime life;   // subscriptions
    Lifetime work;   // builds, cache reads / writes, artwork lookups (renewed at an account switch)
    LocalClock clock;
};

State& state() {
    static State s;
    return s;
}

int64_t today() {
    auto& s = state();
    if (!s.clock) s.clock = systemLocalClock();
    return listen::dayNumber(s.clock(nowUnix()));
}

// Dev (SHADETUBE_DAYLIST_SHIFT=<hours>, docs 5.4): the daylist's clock runs that many hours ahead (negative: behind),
// so another part of the day can be looked at.
int64_t daylistShift() {
    static const int64_t shift = [] {
        const std::string v = envVar("SHADETUBE_DAYLIST_SHIFT");
        const long h = v.empty() ? 0 : std::strtol(v.c_str(), nullptr, 10);
        return static_cast<int64_t>(std::clamp<long>(h, -24 * 14, 24 * 14)) * 3600;
    }();
    return shift;
}

// The part of the day now (Günün listesi follows it).
int64_t currentPeriod() {
    auto& s = state();
    if (!s.clock) s.clock = systemLocalClock();
    return daylist::periodAt(s.clock(nowUnix() + daylistShift())).key();
}

// The genres (app/GenreLookup's first snapshot follows reading artist-genres.json) and the BPM store (bpm.json) have
// loaded: a daylist built before that (at startup) is built again once, so it gets its genres, mood and title.
bool musicKnown() { return genrelookup::revision() > 0 && bpm::loaded(); }

std::string currentUser() {
    if (!source::loggedIn() || !ctx().session) return {};
    return ctx().session->profile().id;
}

void notifyNow() {
    auto& s = state();
    std::erase_if(s.listeners, [](const auto& l) { return l.first.expired(); });
    const auto listeners = s.listeners;   // a listener may subscribe (a page rebuilding)
    for (const auto& [owner, fn] : listeners)
        if (!owner.expired() && fn) fn();
}

// Coalesced: several changes in one message loop turn become one notification.
void notify() {
    auto& s = state();
    if (s.notifyPosted) return;
    s.notifyPosted = true;
    Dispatcher::post([] {
        state().notifyPosted = false;
        notifyNow();
    });
}

// The shown lists: the built ones minus blocked songs, and without the lists that fell below their minimum. The
// daylist also leaves out snoozed songs ("30 gün ertele"), as the player's own picks do.
void applyBlocklist() {
    auto& s = state();
    s.shown.clear();
    for (const auto& l : s.raw) {
        List copy = l;
        const bool keep = copy.kind == Kind::Daylist ? daylist::shown(copy)
                                                     : dropOut(copy, [](const Track& t) { return filters::keepOutOfPicks(t); });   // kara liste + content filters
        if (keep) s.shown.push_back(std::move(copy));
    }
}

std::string artKey(const Track& t) { return t.name + '\x1f' + (t.artists.empty() ? std::string{} : t.artists[0].name); }

// Covers: songs without artwork (the imported history) take it from the Stats page's cache. The first songs of every
// list go in one batch (one request at a time), `lookups` of them looked up; what is found fills every list.
void enrichCovers(size_t lookups) {
    auto& s = state();
    std::vector<Track> heads;
    std::unordered_set<std::string> seen;
    for (const auto& l : s.shown)
        for (size_t i = 0; i < l.tracks.size() && i < 8; ++i)
            if (l.tracks[i].album.images.empty() && seen.insert(artKey(l.tracks[i])).second) heads.push_back(l.tracks[i]);
    if (heads.empty()) return;
    enrichTrackArtwork(heads, lookups, s.work.ref(), [] {
        enrichCovers(0);   // what landed, from the cache now
        notify();
    });
    std::unordered_map<std::string, std::vector<Image>> found;
    for (const auto& t : heads)
        if (!t.album.images.empty()) found.emplace(artKey(t), t.album.images);
    if (found.empty()) return;
    for (auto& l : s.shown)
        for (auto& t : l.tracks)
            if (t.album.images.empty())
                if (const auto it = found.find(artKey(t)); it != found.end()) t.album.images = it->second;
}

// ---- Cache file ---------------------------------------------------------------------------------------------------

json tracksJson(const std::vector<Track>& tracks) {
    json a = json::array();
    for (const auto& t : tracks) a.push_back(toJson(t));
    return a;
}

std::vector<Track> tracksFrom(const json& a) {
    std::vector<Track> out;
    if (a.is_array())
        for (const auto& t : a)
            if (t.is_object()) out.push_back(trackFromJson(t));
    return out;
}

json listJson(const List& l) {
    json j = {{"id", l.id}, {"k", static_cast<int>(l.kind)}, {"n", l.number}, {"s", l.streams}, {"t", tracksJson(l.tracks)}};
    json fresh = json::array();
    for (size_t i = 0; i < l.fresh.size(); ++i)
        if (l.fresh[i]) fresh.push_back(i);
    if (!fresh.empty()) j["f"] = std::move(fresh);
    if (!l.artists.empty()) j["a"] = l.artists;
    if (!l.seedTrackId.empty()) j["st"] = l.seedTrackId;
    if (!l.seedArtistId.empty()) j["sa"] = l.seedArtistId;
    if (l.kind == Kind::Daylist) {
        j["p"] = l.period;
        j["m"] = l.mood;
        if (!l.tags.empty()) j["g"] = l.tags;
    }
    return j;
}

std::optional<List> listFrom(const json& j, int64_t day) {
    if (!j.is_object() || !j.contains("id") || !j["id"].is_string()) return std::nullopt;
    List l;
    l.id = j["id"].get<std::string>();
    const int k = j.value("k", -1);
    if (k < 0 || k > static_cast<int>(Kind::Daylist)) return std::nullopt;
    l.kind = static_cast<Kind>(k);
    l.number = j.value("n", 0);
    l.streams = j.value("s", 0);
    l.day = day;
    l.tracks = tracksFrom(j.value("t", json::array()));
    l.fresh.assign(l.tracks.size(), false);
    if (const auto f = j.find("f"); f != j.end() && f->is_array())
        for (const auto& i : *f)
            if (i.is_number_unsigned() && i.get<size_t>() < l.fresh.size()) l.fresh[i.get<size_t>()] = true;
    if (const auto a = j.find("a"); a != j.end() && a->is_array())
        for (const auto& n : *a)
            if (n.is_string()) l.artists.push_back(n.get<std::string>());
    l.seedTrackId = j.value("st", std::string{});
    l.seedArtistId = j.value("sa", std::string{});
    l.period = j.value("p", int64_t{-1});
    l.mood = j.value("m", -1);
    if (const auto g = j.find("g"); g != j.end() && g->is_array())
        for (const auto& t : *g)
            if (t.is_string()) l.tags.push_back(t.get<std::string>());
    return l;
}

void saveCache() {
    auto& s = state();
    json j = {{"v", kCacheVersion}, {"day", s.builtDay}, {"period", s.builtPeriod}, {"whole", s.daylistWhole},
              {"user", s.builtUser}, {"plays", s.builtPlays}};
    json lists = json::array();
    for (const auto& l : s.raw) lists.push_back(listJson(l));
    j["lists"] = std::move(lists);
    if (s.freshDay == s.builtDay) {
        json fresh = json::object();
        for (const auto& [lead, tracks] : s.fresh) fresh[lead] = tracksJson(tracks);
        j["fresh"] = std::move(fresh);
        j["freshDay"] = s.freshDay;
        j["freshUser"] = s.freshUser;
    }
    if (!s.liked.empty() && s.likedDay == s.builtDay) {
        j["liked"] = tracksJson(s.liked);
        j["likedDay"] = s.likedDay;
        j["likedUser"] = s.likedUser;
    }
    auto text = std::make_shared<std::string>(j.dump(-1, ' ', false, json::error_handler_t::replace));
    // A cache (built again when lost or damaged): flushed and renamed in place, no .old copy (core/SafeFile).
    async(Priority::Low, s.work.ref(), [text, file = cacheFile(), ticket = safefile::ticket()] {
        safefile::write(file, *text, {.keepOld = false, .ticket = ticket});
    }, [](Result<Unit>) {});
}

void loadCache() {
    auto& s = state();
    s.cacheTried = true;
    s.cacheLoading = true;
    async(
        Priority::Normal, s.work.ref(),
        [file = cacheFile()] {
            std::ifstream f(file, std::ios::binary);
            if (!f) return json();
            std::ostringstream ss;
            ss << f.rdbuf();
            return json::parse(ss.str(), nullptr, false);
        },
        [](Result<json> r) {
            auto& s = state();
            s.cacheLoading = false;
            if (r && r->is_object() && r->value("v", 0) == kCacheVersion && !s.builtOnce) {
                const json& j = *r;
                const int64_t day = j.value("day", int64_t{-1});
                for (const auto& e : j.value("lists", json::array()))
                    if (auto l = listFrom(e, day)) s.raw.push_back(std::move(*l));
                s.builtDay = day;
                s.builtPeriod = j.value("period", int64_t{-1});
                s.daylistWhole = j.value("whole", false);
                s.builtUser = j.value("user", std::string{});
                s.builtPlays = j.value("plays", size_t{0});
                s.builtAtMs = steadyMs();
                s.builtOnce = true;
                if (const auto fresh = j.find("fresh"); fresh != j.end() && fresh->is_object()) {
                    for (const auto& [lead, tracks] : fresh->items()) s.fresh[lead] = tracksFrom(tracks);
                    s.freshDay = j.value("freshDay", int64_t{-1});
                    s.freshUser = j.value("freshUser", std::string{});
                }
                if (const auto liked = j.find("liked"); liked != j.end()) {
                    s.liked = tracksFrom(*liked);
                    s.likedDay = j.value("likedDay", int64_t{-1});
                    s.likedUser = j.value("likedUser", std::string{});
                }
                applyBlocklist();
                enrichCovers(0);
                notify();
            }
            ensure();
        });
}

// ---- Building -----------------------------------------------------------------------------------------------------

bool isMbid(const std::string& id) {
    return id.size() == 36 && id[8] == '-' && id[13] == '-' && id[18] == '-' && id[23] == '-';
}

std::string leadKey(const List& mix) {
    if (!mix.seedTrackId.empty()) return mix.seedTrackId;
    if (!mix.seedArtistId.empty()) return mix.seedArtistId;
    return mix.artists.empty() ? std::string{} : "name:" + mix.artists[0];
}

struct Job {
    Input input;
    spotify::Api* api = nullptr;       // logged in: Spotify's liked songs and radios
    std::string user;
    int64_t day = 0;
    std::vector<Track> liked;          // what is known already (the local library's, or Spotify's of today)
    bool fetchLiked = false;
    std::unordered_map<std::string, std::vector<Track>> fresh;   // today's, per mix / daylist lead
    // Günün listesi: the part of the day, the one built for it already (kept for the whole part), and what is known
    // of the songs' genres and sound (immutable snapshots, safe on the worker).
    int64_t period = -1;
    std::optional<List> daylist;
    std::shared_ptr<const genrelookup::Snapshot> genres;
    std::shared_ptr<const bpm::Store> sounds;
    bool whole = false;                // musicKnown() when it was asked for
};

struct Built {
    std::vector<List> lists;
    std::vector<Track> liked;
    bool likedFetched = false;
    std::unordered_map<std::string, std::vector<Track>> fresh;
    int64_t day = 0;
    int64_t period = -1;
    bool whole = false;
    std::string user;
    size_t plays = 0;
};

std::vector<Track> spotifyLiked(spotify::Api* api) {
    std::vector<Track> out;
    int offset = 0;
    for (int page = 0; page < kLikedPages; ++page) {
        if (page) Sleep(300);
        auto p = api->playlistTracks(spotify::Api::kLikedSongsUri, offset, 100);
        const int next = p.nextOffset >= 0 ? p.nextOffset : offset + static_cast<int>(p.items.size());
        for (auto& t : p.items) out.push_back(std::move(t));
        if (next <= offset || next >= p.total) break;
        offset = next;
    }
    return out;
}

// Fresh songs for one mix lead: YouTube Music's radio of a YouTube Music song, Spotify's radio of its song (logged in),
// else ListenBrainz's similar artists' hits.
std::vector<Track> freshFor(spotify::Api* api, const List& mix) {
    std::vector<Track> out;
    if (ytm::isTrackId(mix.seedTrackId)) {
        out = ytm::radio(mix.seedTrackId, 50);
        if (!out.empty()) out.erase(out.begin());   // the seed itself
        return out;
    }
    if (api) {
        if (mix.seedTrackId.rfind("spotify:track:", 0) != 0) return out;
        const std::string uri = api->radioPlaylist(mix.seedTrackId);
        if (uri.empty()) return out;
        Sleep(300);
        out = api->playlistTracks(uri, 0, 50).items;
        return out;
    }
    if (!isMbid(mix.seedArtistId)) return out;
    const auto similar = mb::similarArtists(mix.seedArtistId, 4);
    for (size_t i = 0; i < similar.size() && i < 2; ++i)
        for (auto& t : mb::topTracksForArtist(similar[i].id, 8)) out.push_back(std::move(t));
    return out;
}

Built runJob(Job job) {
    Built b;
    b.day = job.day;
    b.user = job.user;
    b.plays = job.input.plays.size();
    job.input.clock = systemLocalClock();   // a clock per thread
    if (job.fetchLiked && job.api) {
        try {
            job.liked = spotifyLiked(job.api);
            b.likedFetched = true;
        } catch (const std::exception& e) {
            ST_LOG_WARN("smart", "liked songs: {}", e.what());   // keep the previous ones
        }
    }
    job.input.liked = job.liked;
    b.liked = std::move(job.liked);
    b.lists = build(job.input);
    // Fresh songs of the mixes (those of today are reused), then blended in.
    std::vector<std::wstring> known;
    known.reserve(job.input.tracks.size());
    for (const auto& t : job.input.tracks) known.push_back(ListenStats::keysFor(t).track);
    b.fresh = std::move(job.fresh);
    bool first = true;
    for (auto& l : b.lists) {
        if (l.kind != Kind::Mix) continue;
        const std::string lead = leadKey(l);
        if (lead.empty()) continue;
        if (!b.fresh.contains(lead)) {
            try {
                if (!first) Sleep(300);
                first = false;
                b.fresh[lead] = freshFor(job.api, l);
            } catch (const std::exception& e) {
                ST_LOG_WARN("smart", "fresh songs for {}: {}", lead, e.what());   // asked again at the next build
            }
        }
        if (const auto it = b.fresh.find(lead); it != b.fresh.end()) mixFresh(l, it->second, known);
    }
    // Günün listesi, first among the lists: the one of this part of the day as it was built (new plays don't reshuffle
    // it), else a new one with its fresh songs (a radio of its leading song, kept for the day like the mixes').
    b.period = job.period;
    b.whole = job.whole;
    std::optional<List> day = std::move(job.daylist);
    if (!day) {
        daylist::Known knownMusic;
        if (job.sounds)
            knownMusic.sound = [store = job.sounds](const ListenStats::Track& t) {
                const bpm::Music m = store->music(t.id, {}, ListenStats::keysFor(t).track);
                return daylist::Sound{m.bpm, m.energy, m.key};
            };
        if (job.genres)
            knownMusic.genres = [snap = job.genres](const ListenStats::Track& t) { return snap->ofTrack(ListenStats::toCatalog(t)); };
        job.input.now += daylistShift();
        day = daylist::build(job.input, knownMusic);
        if (day) {
            b.period = day->period;
            const std::string lead = leadKey(*day);
            if (!lead.empty() && !b.fresh.contains(lead)) {
                try {
                    if (!first) Sleep(300);
                    b.fresh[lead] = freshFor(job.api, *day);
                } catch (const std::exception& e) {
                    ST_LOG_WARN("smart", "fresh songs for the daylist: {}", e.what());   // none this time
                }
            }
            if (const auto it = b.fresh.find(lead); !lead.empty() && it != b.fresh.end()) daylist::blendFresh(*day, it->second, known);
        }
    }
    if (day) b.lists.insert(b.lists.begin(), std::move(*day));
    return b;
}

void startBuild() {
    auto& s = state();
    s.building = true;
    Job job;
    const auto& stats = listenStats();
    job.input.tracks = stats.tracks();
    job.input.plays = stats.plays();
    job.input.now = nowUnix();
    job.day = today();
    job.user = currentUser();
    job.api = job.user.empty() ? nullptr : source::activeApi();
    if (!job.api) {
        job.liked = ctx().library.liked();
    } else if (s.likedDay == job.day && s.likedUser == job.user) {
        job.liked = s.liked;
    } else {
        job.fetchLiked = true;
        if (s.likedUser == job.user) job.liked = s.liked;   // yesterday's, if today's fetch fails
    }
    if (s.freshDay == job.day && s.freshUser == job.user) job.fresh = s.fresh;
    job.period = currentPeriod();
    if (s.builtUser == job.user && s.daylistWhole)
        for (const auto& l : s.raw)
            if (l.kind == Kind::Daylist && l.period == job.period) job.daylist = l;
    job.whole = job.daylist.has_value() || musicKnown();
    if (!job.daylist) {
        job.genres = genrelookup::snapshot();
        job.sounds = bpm::snapshot();
    }
    async(Priority::Low, s.work.ref(), [job = std::move(job)]() mutable { return runJob(std::move(job)); },
          [](Result<Built> r) {
              auto& s = state();
              s.building = false;
              if (!r) {
                  ST_LOG_WARN("smart", "building the lists failed: {}", r.errorMessage());
                  return;
              }
              s.raw = std::move(r->lists);
              s.builtDay = r->day;
              s.builtPeriod = r->period;
              s.daylistWhole = r->whole;
              s.builtUser = r->user;
              s.builtPlays = r->plays;
              s.builtAtMs = steadyMs();
              s.builtOnce = true;
              if (r->likedFetched) {
                  s.liked = std::move(r->liked);
                  s.likedDay = r->day;
                  s.likedUser = r->user;
              }
              s.fresh = std::move(r->fresh);
              s.freshDay = r->day;
              s.freshUser = r->user;
              ST_LOG_INFO("smart", "{} list(s) built from {} plays", s.raw.size(), s.builtPlays);
              applyBlocklist();
              enrichCovers(kCoverLookups);
              saveCache();
              notify();
              // The daylist's artists whose genres aren't known yet: learnt in the background (app/GenreLookup, while
              // its lookups are on), so the next part's daylist knows them.
              for (const auto& l : s.raw) {
                  if (l.kind != Kind::Daylist) continue;
                  std::vector<catalog::ArtistRef> artists;
                  for (size_t i = 0; i < l.tracks.size() && artists.size() < kDaylistGenreLookups; ++i)
                      if (!l.fresh[i] && !l.tracks[i].artists.empty()) artists.push_back(l.tracks[i].artists[0]);
                  genrelookup::want(artists);
              }
          });
}

void wire() {
    auto& s = state();
    s.wired = true;
    listenStats().subscribe(s.life.ref(), [] { ensure(); });
    if (ctx().session) ctx().session->subscribe(s.life.ref(), [] { ensure(); });
    auto reapply = [] {
        applyBlocklist();
        enrichCovers(0);
        notify();
    };
    blacklist::onChanged(reapply);
    filters::onChanged(reapply);
    snooze::onChanged(reapply);   // the daylist leaves snoozed songs out
    // Günün listesi follows the part of the day, also while the app just stays open: a new part starts a build (the
    // other lists come out the same: their order is seeded by the day).
    ctx().housekeepingHooks.push_back([] {
        auto& s = state();
        if (!s.builtOnce || s.building || s.cacheLoading || steadyMs() < s.periodCheckAfterMs) return;
        if (currentPeriod() == s.builtPeriod && (s.daylistWhole || !musicKnown())) return;
        s.periodCheckAfterMs = steadyMs() + kPeriodRecheckMs;   // a build that fails isn't started again every tick
        ensure();
    });
    // Another Spotify account: its own lists (built from its history), from its cache file, rebuilt when due.
    ctx().accountLeaveHooks.push_back([] {
        auto& s = state();
        s.work.renew();   // a build / cache read for the account that is leaving
        s.building = s.cacheLoading = false;
    });
    ctx().accountEnterHooks.push_back([] {
        auto& s = state();
        s.raw.clear();
        s.shown.clear();
        s.builtOnce = false;
        s.builtDay = -1;
        s.builtPeriod = -1;
        s.daylistWhole = false;
        s.builtUser.clear();
        s.builtPlays = 0;
        s.liked.clear();
        s.likedDay = -1;
        s.likedUser.clear();
        s.fresh.clear();
        s.freshDay = -1;
        s.freshUser.clear();
        s.cacheTried = false;
        notify();
        ensure();
    });
}

} // namespace

const std::vector<List>& lists() { return state().shown; }

const List* find(const std::string& id) {
    for (const auto& l : state().shown)
        if (l.id == id) return &l;
    return nullptr;
}

void ensure() {
    auto& s = state();
    if (!s.wired) wire();
    if (!s.cacheTried) {
        loadCache();   // then ensure() again
        return;
    }
    if (s.cacheLoading || s.building || !listenStats().loaded()) return;
    // A saved Spotify session still connecting: build once it has (its notification calls ensure() again), not twice.
    // One that waits offline for its next try may take long: build now.
    if (ctx().session && ctx().session->state() == spotify::SessionState::Connecting && !ctx().session->offline()) return;
    const std::string user = currentUser();
    const size_t plays = listenStats().playCount();
    const bool due = !s.builtOnce || s.builtDay != today() || s.builtPeriod != currentPeriod() || s.builtUser != user ||
                     (!s.daylistWhole && musicKnown()) ||
                     (plays != s.builtPlays && steadyMs() - s.builtAtMs >= kRebuildAfterMs);
    if (due) startBuild();
}

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { state().listeners.emplace_back(std::move(owner), std::move(fn)); }

std::wstring title(const List& l) {
    switch (l.kind) {
    case Kind::Mix: return i18n::format(tr(L"Günün karışımı {}"), {std::to_wstring(l.number)});
    case Kind::Month: return tr(L"Bu ayın favorileri");
    case Kind::Discoveries: return tr(L"Yeni keşiflerin");
    case Kind::Rediscover: return tr(L"Tekrar keşfet");
    case Kind::Forgotten: return tr(L"Unutulan beğeniler");
    case Kind::Best: return tr(L"Tüm zamanların en iyileri");
    case Kind::Year: return i18n::format(tr(L"{} en iyileri"), {std::to_wstring(l.number)});
    case Kind::Daylist: return daylist::title(l);
    }
    return {};
}

std::wstring subtitle(const List& l) {
    if (l.kind == Kind::Daylist) return tr(L"Günün listesi");
    if (l.kind == Kind::Mix && !l.artists.empty()) {
        std::wstring names = toWide(l.artists[0]);
        if (l.artists.size() > 1) names += L", " + toWide(l.artists[1]);
        return l.artists.size() > 2 ? i18n::format(tr(L"{} ve daha fazlası"), {names}) : names;
    }
    return i18n::plural(L"{} şarkı", static_cast<int64_t>(l.tracks.size()));
}

std::wstring why(const List& l) {
    switch (l.kind) {
    case Kind::Mix: {
        std::wstring s = i18n::format(tr(L"{} ve birlikte dinlediğin sanatçılar. Her gün yenilenir."),
                                      {l.artists.empty() ? std::wstring{} : toWide(l.artists[0])});
        const auto fresh = std::count(l.fresh.begin(), l.fresh.end(), true);
        if (fresh > 0) s += L" " + i18n::plural(L"{} yeni öneri içerir.", fresh);
        return s;
    }
    case Kind::Month:
        return i18n::format(tr(L"Son 30 günde en çok dinlediklerin ({}). Her gün yenilenir."),
                            {i18n::plural(L"{} dinleme", l.streams)});
    case Kind::Discoveries: return tr(L"Son 30 günde ilk kez dinleyip yeniden açtığın şarkılar. Her gün yenilenir.");
    case Kind::Rediscover: return tr(L"Çok dinlediğin ama üç aydır açmadığın şarkılar. Her gün yeni bir seçki.");
    case Kind::Forgotten:
        return i18n::format(tr(L"Beğendiğin ama neredeyse hiç dinlemediğin şarkılar ({}). Her gün yeni bir seçki."),
                            {i18n::plural(L"{} şarkı", l.streams)});
    case Kind::Best:
        return i18n::format(tr(L"Tüm zamanlarda en çok dinlediklerin, yakın zamanda dinlediklerin önde ({})."),
                            {i18n::plural(L"{} dinleme", l.streams)});
    case Kind::Year:
        return i18n::format(tr(L"{} yılında en çok dinlediğin şarkılar ({})."),
                            {std::to_wstring(l.number), i18n::plural(L"{} dinleme", l.streams)});
    case Kind::Daylist: return daylist::why(l);
    }
    return {};
}

Color tone(const List& l) {
    if (l.kind != Kind::Daylist) return tileColor(l.id);
    // Günün listesi: the deep shade of the part of the day's sky (geç gece violet, sabah amber ... gece indigo).
    static constexpr uint32_t kTones[daylist::kParts] = {0x221A35, 0x3A2A1C, 0x1D2A38, 0x3A2616, 0x33203A, 0x1A1E3A};
    return Color::rgb(kTones[static_cast<int>(daylist::periodOfKey(l.period).part)]);
}

namespace {

// The short name on the cover's band.
std::wstring bandTitle(const List& l) {
    switch (l.kind) {
    case Kind::Mix: return i18n::format(tr(L"Karışım {}"), {std::to_wstring(l.number)});
    case Kind::Month: return tr(L"Bu ay");
    case Kind::Discoveries: return tr(L"Keşifler");
    case Kind::Rediscover: return tr(L"Tekrar keşfet");
    case Kind::Forgotten: return tr(L"Beğeniler");
    case Kind::Best: return tr(L"En iyiler");
    case Kind::Year: return std::to_wstring(l.number);
    case Kind::Daylist: return daylist::partName(daylist::periodOfKey(l.period));
    }
    return {};
}

std::wstring bandLabel(const List& l) {
    if (l.kind == Kind::Daylist) return toUpperTr(tr(L"Günün listesi"));
    return toUpperTr(l.kind == Kind::Year ? std::wstring(tr(L"Yıl özeti")) : std::wstring(tr(L"Senin için")));
}

const char* kindIcon(Kind k) {
    switch (k) {
    case Kind::Mix: return "shuffle";
    case Kind::Month: return "calendar";
    case Kind::Discoveries: return "search";
    case Kind::Rediscover: return "refresh";
    case Kind::Forgotten: return "heart";
    case Kind::Best: return "stats";
    case Kind::Year: return "calendar";
    case Kind::Daylist: return "clock";
    }
    return "playlist";
}

// ---- Günün listesi's cover ------------------------------------------------------------------------------------------
// The same layout as the other lists' (covers above a band with the name), drawn in the colors of the part of the
// day: its sky's two colors on the band's rule and behind a list without covers, and the sun or the moon where it
// stands at that time (rising in the morning, high at noon, low in the afternoon, setting in the evening, the moon at
// night, the moon and a few stars before dawn).

struct Sky {
    Color low, high;   // the horizon's color, the upper sky's
};

Sky skyOf(daylist::Part p) {
    switch (p) {
    case daylist::Part::Morning: return {Color::rgb(0xFF9F6B), Color::rgb(0xFFD58A)};
    case daylist::Part::Noon: return {Color::rgb(0xFFD966), Color::rgb(0x8CCBFF)};
    case daylist::Part::Afternoon: return {Color::rgb(0xFF8A4C), Color::rgb(0xFFC46B)};
    case daylist::Part::Evening: return {Color::rgb(0xFF6F7A), Color::rgb(0xA27BFF)};
    case daylist::Part::Night: return {Color::rgb(0x5E6BFF), Color::rgb(0xB8C2FF)};
    case daylist::Part::LateNight: return {Color::rgb(0x7A5CFF), Color::rgb(0x5FC8FF)};
    }
    return {accent().base, accent().hover};
}

// The sun / the moon of a part in `r` (a square-ish area), `bg` the color behind it (the moon's shadow is cut with it).
void drawSkyGlyph(gfx::Canvas& c, daylist::Part part, const Rect& r, Color bg) {
    const Sky sky = skyOf(part);
    const float rad = std::min(r.w, r.h) * 0.3f;
    const float cx = r.cx();
    switch (part) {
    case daylist::Part::Morning:
    case daylist::Part::Evening: {
        // Half a sun on the horizon, a soft glow around it.
        const float horizon = r.y + r.h * 0.68f;
        c.pushClip({r.x, r.y, r.w, horizon - r.y});
        c.fillRadialGradient({cx - rad * 2.2f, horizon - rad * 2.2f, rad * 4.4f, rad * 4.4f}, {cx, horizon}, rad * 2.2f,
                             sky.low.withAlpha(0.35f), sky.low.withAlpha(0.f));
        c.fillCircle({cx, horizon}, rad, part == daylist::Part::Morning ? sky.high : sky.low);
        c.popClip();
        c.line({r.x + r.w * 0.1f, horizon}, {r.right() - r.w * 0.1f, horizon}, sky.low.withAlpha(0.9f), std::max(1.5f, rad * 0.12f));
        break;
    }
    case daylist::Part::Noon:
    case daylist::Part::Afternoon: {
        const float cy = part == daylist::Part::Noon ? r.y + r.h * 0.4f : r.y + r.h * 0.55f;
        c.fillRadialGradient({cx - rad * 2.2f, cy - rad * 2.2f, rad * 4.4f, rad * 4.4f}, {cx, cy}, rad * 2.2f,
                             sky.low.withAlpha(0.35f), sky.low.withAlpha(0.f));
        c.fillCircle({cx, cy}, rad * 0.9f, sky.low);
        break;
    }
    case daylist::Part::Night:
    case daylist::Part::LateNight: {
        // A crescent: the moon, its shadow cut out with the background. Moonlight is pale: on a light theme's pale
        // band the deeper sky color stands out instead.
        const Color moon = gfx::isLightTheme() ? sky.low : sky.high;
        const float cy = r.y + r.h * 0.45f;
        c.fillRadialGradient({cx - rad * 2.2f, cy - rad * 2.2f, rad * 4.4f, rad * 4.4f}, {cx, cy}, rad * 2.2f,
                             moon.withAlpha(0.22f), moon.withAlpha(0.f));
        c.fillCircle({cx, cy}, rad * 0.85f, moon);
        c.fillCircle({cx + rad * 0.42f, cy - rad * 0.28f}, rad * 0.72f, bg);
        if (part == daylist::Part::LateNight) {
            const float s = std::max(1.2f, rad * 0.09f);
            c.fillCircle({cx - rad * 1.25f, cy - rad * 0.7f}, s, moon);
            c.fillCircle({cx + rad * 1.3f, cy + rad * 0.55f}, s * 0.8f, moon);
            c.fillCircle({cx - rad * 0.55f, cy + rad * 1.15f}, s * 0.7f, moon);
        }
        break;
    }
    }
}

// Up to four distinct covers from the list's songs, in list order.
std::vector<std::vector<Image>> coversOf(const List& l) {
    std::vector<std::vector<Image>> out;
    std::unordered_set<std::string> seen;
    for (const auto& t : l.tracks) {
        const auto* img = catalog::pickImage(t.album.images, 300);
        if (!img || img->url.empty() || !seen.insert(img->url).second) continue;
        out.push_back(t.album.images);
        if (out.size() == 4) break;
    }
    return out;
}

} // namespace

void drawCover(gfx::Canvas& c, const List& l, const Rect& r, float radius) {
    const auto& col = colors();
    const Color fill = tileFill(tone(l));
    const bool day = l.kind == Kind::Daylist;
    const daylist::Part part = day ? daylist::periodOfKey(l.period).part : daylist::Part::Morning;
    const Sky sky = skyOf(part);
    const float band = std::round(r.h * 0.3f);
    const Rect art{r.x, r.y, r.w, r.h - band};
    c.pushRoundedClip(r, radius);
    c.fillRect(r, fill);
    const auto covers = coversOf(l);
    if (covers.size() >= 4) {
        const float w = art.w / 2, h = art.h / 2;
        for (size_t i = 0; i < 4; ++i)
            drawArtwork(c, covers[i], {art.x + (i % 2) * w, art.y + (i / 2) * h, w, h}, 0, Placeholder::Album, false, Priority::Low);
    } else if (!covers.empty()) {
        drawArtwork(c, covers[0], art, 0, Placeholder::Album, false, Priority::Low);
    } else if (day) {
        // No covers (an imported history): the part's sky, its glow rising from the horizon, and the sun / the moon.
        c.fillLinearGradient(art, {art.x, art.y}, {art.x, art.bottom()}, fill, Color::lerp(fill, sky.low, 0.28f));
        drawSkyGlyph(c, part, art.center(art.h * 0.8f, art.h * 0.8f), Color::lerp(fill, sky.low, 0.14f));
    } else {
        const float s = std::round(art.h * 0.34f);
        c.icon(kindIcon(l.kind), art.center(s, s), col.fgSecondary);
    }
    // The band: an accent rule (the daylist: its sky's colors), the kind in mono and the short name, sized to the cover.
    const Rect b{r.x, r.bottom() - band, r.w, band};
    c.fillRect(b, fill);
    const Rect rule{b.x, b.y, b.w, std::max(2.f, std::round(r.w / 80))};
    if (day) c.fillLinearGradient(rule, {rule.x, rule.y}, {rule.right(), rule.y}, sky.low, sky.high);
    else c.fillRect(rule, accent().base);
    const float pad = std::round(r.w * 0.07f);
    const float labelSize = std::clamp(r.w * 0.05f, 8.f, 11.f);
    const float baseTitle = std::clamp(r.w * 0.11f, 13.f, 26.f);
    float titleSize = baseTitle;
    float textW = b.w - pad * 2;
    const std::wstring name = bandTitle(l);
    // "Cumartesi sabaha karşı" is longer than the other lists' short names: smaller until it fits (measured again at
    // each size: the font's optical size makes small text wider than a plain scale-down).
    auto fit = [&](float width) {
        float size = baseTitle;
        for (int i = 0; width > 0 && i < 6 && size > 9.f; ++i) {
            gfx::Text probe(name, type::title.withSize(size));
            const float w = probe.measure().w;
            if (w <= width) break;
            size = std::max(9.f, size * width / w * 0.98f);
        }
        return size;
    };
    if (day) {
        // The sun / the moon at the band's end (without covers it fills the art already), unless the name would have
        // to shrink a lot beside it: then the name takes the room.
        const float g = std::round(band * 0.7f);
        if (!covers.empty() && fit(textW - g * 0.8f) >= baseTitle * 0.75f) {
            drawSkyGlyph(c, part, {b.right() - pad * 0.6f - g, b.y + (band - g) * 0.5f, g, g}, fill);
            textW -= g * 0.8f;
        }
        titleSize = fit(textW);
    }
    c.text(bandLabel(l), type::monoLabel.withSize(labelSize), {b.x + pad, b.y + band * 0.18f, textW, labelSize * 1.5f},
           col.fgSecondary);
    c.text(name, type::title.withSize(titleSize), {b.x + pad, b.y + band * 0.18f + labelSize * 1.5f, textW, titleSize * 1.3f},
           col.fgPrimary);
    c.popLayer();
}

namespace {

// Page transitions: a smart list's generated cover as a SharedCover (drawn by drawCover at any size; key "smart:<id>").
SharedCover smartCover(const ui::Widget& owner, const Rect& local, std::shared_ptr<const List> list) {
    SharedCover s;
    s.rect = owner.toWindow(local);
    s.radius = 2;
    s.owner = &owner;
    s.key = "smart:" + list->id;
    s.paint = [list](gfx::Canvas& c, const Rect& r, float radius) { drawCover(c, *list, r, radius); };
    return s;
}

// A smart list's card: the generated cover, the name and a line under it; hover play button like MediaCard.
class SmartCard : public ui::Widget, public CoverSource {
public:
    explicit SmartCard(List list)
        : list_(std::move(list)), title_(title(list_), type::body.withSize(13)), subtitle_(subtitle(list_), type::caption) {
        focusable = true;
        shared_ = std::make_shared<const List>(list_);
    }
    bool coverFor(const std::string& key, SharedCover& out) override {
        if (key != "smart:" + list_.id) return false;
        out = smartCover(*this, artRect(), shared_);
        return true;
    }
    float preferredHeight(float width) override { return width + 10 + 18 + 4 + 16; }
    bool onMouseDown(const ui::MouseEvent& e) override {
        if (e.button == ui::MouseButton::Right) {
            menu(e.windowPos);
            return false;
        }
        if (e.button != ui::MouseButton::Left) return false;
        playPressed_ = playRect().contains(e.pos);
        (playPressed_ ? playPressA_ : press_).to(1, ui::motion::microMs(80));
        invalidate();
        return true;
    }
    void onMouseUp(const ui::MouseEvent& e) override {
        press_.to(0, ui::motion::microMs(160));
        playPressA_.to(0, ui::motion::microMs(160));
        playPressed_ = false;
        invalidate();
        if (!rect().contains(e.pos)) return;
        open(playRect().contains(e.pos));
    }
    void onMouseMove(const ui::MouseEvent& e) override {
        const bool hot = playRect().contains(e.pos);
        if (hot != playHot_) {
            playHot_ = hot;
            playHotA_.to(hot ? 1.f : 0.f, ui::motion::microMs(ui::motion::fast));
            invalidate();
        }
    }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override {
        hover_.to(0, ui::motion::microMs(ui::motion::fast));
        playHot_ = false;
        playHotA_.to(0, ui::motion::microMs(ui::motion::fast));
    }
    LPCWSTR cursor() const override { return IDC_HAND; }
    bool activatable() const override { return true; }
    bool onActivate() override {
        press_.snap(ui::motion::micro() ? 1.f : 0.f);
        press_.to(0, ui::motion::microMs(160));
        open(false);
        return true;
    }
    bool onKeyDown(const ui::KeyEvent& e) override {
        if (e.vk != VK_APPS && !(e.vk == VK_F10 && e.shift)) return false;
        const Rect a = toWindow(artRect());
        menu({a.x + 12, a.bottom() - 12});
        return true;
    }
    Rect focusRect() const override { return rect(); }

    void paint(Canvas& c) override {
        const auto& col = colors();
        const float pointer = hover_.value(), p = press_.value();
        const float h = std::max(pointer, keyboardFocused() ? 1.f : 0.f);
        const Rect art = artRect();
        const float shown = pagetx::presence(this);   // 0: the page transition draws this cover
        // MediaCard's hover look (ui::card).
        c.pushTransform(gfx::Matrix::Translation(0, ui::card::lift(pointer, p)));
        c.pushScale(ui::card::pressScale(p), {art.cx(), art.cy()});
        if (shown > 0.f) {
            ui::card::paintBack(c, art, h * shown);
            drawCover(c, list_, art, gfx::radii().art);
            ui::card::paintEdge(c, art, h);
            ui::card::paintPlay(c, playRect(), {h, playHotA_.value(), playPressA_.value()}, accent().base,
                                accent().hover, accent().onAccent);
        }
        c.popTransform();
        const Rect tr{rect().x, art.bottom() + 10, rect().w, 18};
        c.text(title_, tr, col.fgPrimary, gfx::VAlign::Center);
        c.text(subtitle_, {rect().x, tr.bottom() + 2, rect().w, 16}, col.fgSecondary, gfx::VAlign::Center);
        c.popTransform();
    }

private:
    Rect artRect() const { return {rect().x, rect().y, rect().w, rect().w}; }
    // Just above the band, so the name on the cover stays readable.
    Rect playRect() const {
        const Rect a = artRect();
        return {a.right() - 12 - 48, a.bottom() - std::round(a.h * 0.3f) - 12 - 48, 48, 48};
    }
    void open(bool play) const {
        const std::string id = list_.id + (play ? "#play" : "");   // navigating destroys this card: copy first
        pagetx::arm(smartCover(*this, artRect(), shared_));
        ctx().router->navigate({RouteKind::SmartList, id});
    }
    void menu(gfx::Point at) const {
        const std::string id = list_.id;
        const std::vector<Track> tracks = list_.tracks;
        const std::wstring name = title(list_);
        ui::Menu::open(ctx().window, at,
                       {{tr(L"Aç"), "arrow-up-right", L"", [id] { ctx().router->navigate({RouteKind::SmartList, id}); }},
                        {tr(L"Çal"), "play", L"", [id] { ctx().router->navigate({RouteKind::SmartList, id + "#play"}); }},
                        {tr(L"Tümünü sıraya ekle"), "queue", L"", [tracks] {
                             ctx().player->enqueue(tracks);
                             toast(tr(L"Sıraya eklendi"));
                         }},
                        ui::MenuItem::sep(),
                        {tr(L"Çalma listesi olarak kaydet"), "plus", L"", [tracks] {
                             promptNewPlaylist([](const std::string& pid) { ctx().router->navigate({RouteKind::Playlist, pid}); },
                                               tracks);
                         }}});
    }

    List list_;
    std::shared_ptr<const List> shared_;   // the same list for the page transition's painter
    gfx::Text title_, subtitle_;
    ui::Anim hover_, press_;
    bool playHot_ = false;
    bool playPressed_ = false;
    ui::Anim playHotA_, playPressA_;
};

// "Senin için listeler": header + cards, rebuilt when the lists change; hidden while there is none.
class SmartSection : public ui::Column {
public:
    explicit SmartSection(int maxRows, std::function<ui::Widget*(ui::Column*)> makeRow = {})
        : ui::Column(0), maxRows_(maxRows), makeRow_(std::move(makeRow)) {
        hitTestVisible = false;
        subscribe(life_.ref(), [this] { rebuild(); });
        blends::subscribe(life_.ref(), [this] { rebuild(); });   // the blends' cards follow the smart lists'
        rebuild();
        ensure();
    }

private:
    void rebuild() {
        clearChildren();
        const auto& all = lists();
        // Shown while there is a list or a blend (the "Blend oluştur" card comes with them).
        setVisible(!all.empty() || blends::any());
        if (all.empty() && !blends::any()) {
            requestLayout();
            return;
        }
        add<SectionHeader>(tr(L"Senin için listeler"), toUpperTr(tr(L"Her gün yenilenir")));
        ui::Widget* row = nullptr;
        if (makeRow_) {
            row = makeRow_(this);
        } else {
            auto* grid = add<ui::Grid>(cardMinCell(), gfx::metrics::cardGap, [](float w) { return w + 10 + 18 + 4 + 16; }, maxRows_);
            setSpacingBefore(grid, 16);
            row = grid;
        }
        for (const auto& l : all) row->add<SmartCard>(l);
        blends::addCards(row);
        requestLayout();
        invalidate();
    }

    int maxRows_;
    std::function<ui::Widget*(ui::Column*)> makeRow_;
    Lifetime life_;
};

// ---- The list page --------------------------------------------------------------------------------------------------

class SmartHeader : public HeroHeader {
public:
    SmartHeader() {
        play_ = add<ui::PlayButton>(ui::PlayButton::Look::Accent);
        shuffle_ = add<Button>(ButtonKind::Secondary, tr(L"Karıştır"), "shuffle");
        add_ = add<Button>(ButtonKind::IconOutline, L"", "plus");
        more_ = add<Button>(ButtonKind::IconOutline, L"", "more");
        add_->setTooltip(tr(L"Çalma listesine ekle"));
        more_->setTooltip(tr(L"Diğer seçenekler"));
        gfx::TextOptions wrap;
        wrap.wrap = true;
        wrap.maxLines = 2;
        why_ = gfx::Text({}, type::secondary, wrap);
    }
    void setList(const List& l) {
        list_ = l;
        shared_ = std::make_shared<const List>(l);   // the page transition's painter keeps its own copy
        setTitle(title(l));
        why_.setText(why(l));
        int64_t ms = 0;
        for (const auto& t : l.tracks) ms += t.durationMs;
        totalMs_ = ms;
        // The tint: the list's tile tone, lifted from its deep cover shade to a color that reads as a wash.
        const gfx::Hsl h = gfx::toHsl(tone(l));
        setTintColor(gfx::fromHsl({h.h, std::max(h.s, 0.35f), 0.5f}));
        requestLayout();
        invalidate();
    }
    float preferredHeight(float w) override { return heightFor(w, 56 + 24); }
    void layout() override {
        // Texts (header-local), as on the playlist page (a phone: under the cover); then the buttons.
        const float tx = textX(), tw = std::max(0.f, rect().w - tx);
        const float th = fitTitle(tw, {88.f, 72.f, 56.f, 44.f, 36.f}, 56.f, type::displayXL);
        whyW_ = std::min(tw, 640.f);
        whyH_ = why_.empty() ? 0.f : std::ceil(why_.measure(whyW_).h);
        float ty = textTop(kCoverSize - th - 30 - (why_.empty() ? 0.f : whyH_ + 6));
        labelY_ = ty - 26;
        contentTop_ = labelY_;
        titleBox_ = {tx - titleSize_ * 0.04f, ty, tw, th};
        ty += th + 10;
        whyY_ = ty;
        if (!why_.empty()) ty += whyH_ + 6;
        metaY_ = ty;
        const float y = rowTop(metaY_ + 22);
        play_->setRect({0, y, 56, 56});
        const float sw = shuffle_->naturalWidth();
        shuffle_->setRect({56 + 16, y + 8, sw, 40});
        float x = 56 + 16 + sw + 14;
        for (auto* b : {add_, more_}) {
            b->setRect({x, y + 8, 40, 40});
            x += 40 + 14;
        }
    }
    void drawCover(Canvas& c, const Rect& r, float radius) override { smart::drawCover(c, list_, r, radius); }

    Button *add_, *more_;

protected:
    void paintContent(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        const float tx = r.x + textX(), tw = std::max(0.f, r.right() - tx);
        const std::wstring label = list_.kind == Kind::Year
                                       ? toUpperTr(tr(L"Yıl özeti")) + L" · " + std::to_wstring(list_.number)
                                   : list_.kind == Kind::Daylist
                                       ? toUpperTr(tr(L"Günün listesi")) + L" · " + toUpperTr(tr(L"Otomatik liste"))
                                       : toUpperTr(tr(L"Senin için")) + L" · " + toUpperTr(tr(L"Otomatik liste"));
        c.text(label, type::monoLabel, {tx, r.y + labelY_, tw, 14}, col.fgSecondary);
        if (!why_.empty()) c.text(why_, {tx, r.y + whyY_, whyW_, whyH_}, col.fgSecondary);
        std::wstring meta = L"ShadeTube · " + i18n::plural(L"{} şarkı", static_cast<int64_t>(list_.tracks.size()));
        if (totalMs_ > 0) meta += L" · " + totalDuration(totalMs_);
        c.text(meta, type::secondary, {tx, r.y + metaY_ + 2, tw, 20}, col.fgSecondary);
    }

public:
    // The page transition's cover: the generated one, painted at any size (key "smart:<id>").
    SharedCover sharedCover(const ui::Widget& owner, const Rect& local) override {
        return shared_ ? smartCover(owner, local, shared_) : SharedCover{};
    }

private:
    List list_;
    std::shared_ptr<const List> shared_;
    gfx::Text why_;
    float labelY_ = 0, whyY_ = 0, whyW_ = 0, whyH_ = 0, metaY_ = 0;
    int64_t totalMs_ = 0;
};

class SmartListPage : public ScrollPage {
public:
    SmartListPage(std::string id, bool autoplay) : id_(std::move(id)), autoplay_(autoplay) {
        enableCollapse();   // the header collapses into a compact bar (app/CollapsingHeader)
        subscribe(life_.ref(), [this] { refresh(); });
        ensure();
        refresh();
    }

    // Page transitions: the header's generated cover (HeaderCover, which the collapsing bar moves; while the lists
    // build: where it will be).
    bool coverSlot(SharedCover& out) override {
        if (header_) return headerCoverSlot(out);
        return loadingCoverSlot(out);
    }

private:
    std::string contextUri() const { return "smart:" + id_; }
    bool isPlayingThis() const {
        auto* p = ctx().player;
        return p && p->isPlaying() && p->context().uri == contextUri();
    }

    // A build landed / covers were found: rebuild when the songs changed, else just repaint the header.
    void refresh() {
        const List* l = find(id_);
        if (!l) {
            if (state().builtOnce && !state().building) showMissing();
            else if (!header_) showSkeleton(8);
            return;
        }
        std::vector<std::string> ids;
        for (const auto& t : l->tracks) ids.push_back(t.id);
        if (header_ && ids == ids_) {
            header_->setList(*l);
            return;
        }
        ids_ = std::move(ids);
        const float y = scroll_->scrollY();
        build(*l);
        if (y > 0) {
            scroll_->layout();
            scroll_->scrollTo(y, false);
        }
    }

    void showMissing() {
        header_ = nullptr;
        table_ = nullptr;
        ids_.clear();
        auto* c = resetContent();
        c->add<MessagePanel>("playlist", tr(L"Bu liste şu an yok"),
                             tr(L"Otomatik listeler dinledikçe oluşur ve her gün yenilenir; bu liste için yeterli dinleme "
                                L"kalmamış olabilir."),
                             tr(L"Kitaplığa dön"), [] { ctx().router->navigate({RouteKind::Library}); });
        contentReady();
    }

    void build(const List& l) {
        auto* c = resetContent(28.f);
        header_ = c->add<SmartHeader>();
        header_->setList(l);
        TrackTable::Options opts;
        opts.showAdded = false;
        table_ = c->add<TrackTable>(opts);
        tracks_ = l.tracks;
        attachHeader(header_, table_, table_);
        header_->isPlaying = [this] { return isPlayingThis(); };
        table_->onPlay = [this](int i) { playFrom(i, false); };
        header_->play_->onClick = [this] { playFrom(-1, false); };
        header_->shuffle_->onClick = [this] { playFrom(-1, true); };
        header_->add_->onClick = [this] {
            const Rect br = header_->add_->toWindow(header_->add_->rect());
            showAddToPlaylistMenu(table_->displayedTracks(), {br.x, br.bottom() + 6});
        };
        header_->more_->onClick = [this] {
            const Rect br = header_->more_->toWindow(header_->more_->rect());
            const auto tracks = table_->displayedTracks();
            ui::Menu::open(ctx().window, {br.x, br.bottom() + 6},
                           {{tr(L"Tümünü sıraya ekle"), "queue", L"", [tracks] {
                                 ctx().player->enqueue(tracks);
                                 toast(tr(L"Sıraya eklendi"));
                             }},
                            {tr(L"Çalma listesi olarak kaydet"), "plus", L"", [tracks] {
                                 promptNewPlaylist(
                                     [](const std::string& pid) { ctx().router->navigate({RouteKind::Playlist, pid}); }, tracks);
                             }}});
        };
        // Songs from the imported history have no covers: from the Stats page's cache, a few more looked up.
        enrichTrackArtwork(tracks_, 24, life_.ref(), [this] { artLanded(); });
        table_->setTracks(tracks_);
        scroll_->contentChanged();
        contentReady();
        if (autoplay_) {
            autoplay_ = false;
            playFrom(-1, false);
        }
    }

    void artLanded() {
        if (artPosted_ || !table_) return;
        artPosted_ = true;
        Dispatcher::post([this, ref = life_.ref()] {
            if (ref.expired()) return;
            artPosted_ = false;
            if (!table_) return;
            enrichTrackArtwork(tracks_, 0, life_.ref(), {});
            table_->setTracks(tracks_);
            invalidate();
        });
    }

    void playFrom(int displayIndex, bool shuffle) {
        auto* p = ctx().player;
        if (!p || !table_ || !header_) return;
        // The play button toggles what this list started; shuffle always starts it again, shuffled.
        if (!shuffle && displayIndex < 0 && isPlayingThis()) {
            p->togglePause();
            return;
        }
        if (!shuffle && displayIndex < 0 && p->context().uri == contextUri() && p->status() == player::Status::Paused) {
            p->play();
            return;
        }
        auto tracks = table_->displayedTracks();
        if (tracks.empty()) return;
        if (shuffle) p->setShuffle(true);
        const List* l = find(id_);
        p->playContext(std::move(tracks), displayIndex, {contextUri(), l ? title(*l) : std::wstring{}});
    }

    std::string id_;
    bool autoplay_;
    SmartHeader* header_ = nullptr;
    TrackTable* table_ = nullptr;
    std::vector<Track> tracks_;
    std::vector<std::string> ids_;
    bool artPosted_ = false;
};

} // namespace

void addSection(ui::Column* c, int maxRows) { c->add<SmartSection>(maxRows); }
void addSection(ui::Column* c, std::function<ui::Widget*(ui::Column*)> makeRow) {
    c->add<SmartSection>(1, std::move(makeRow));
}

} // namespace smart

std::unique_ptr<Page> makeSmartListPage(const std::string& rawId) {
    if (rawId.rfind("blend:", 0) == 0) return makeBlendPage(rawId.substr(6));   // a Blend (app/BlendPage.cpp)
    if (rawId.rfind("rule", 0) == 0) return makeRuleListPage(rawId);            // Kurallı listeler (app/RuleListsPage)
    std::string id = rawId;
    bool autoplay = false;
    if (const auto hash = id.find("#play"); hash != std::string::npos) {
        id.resize(hash);
        autoplay = true;
    }
    return std::make_unique<smart::SmartListPage>(id, autoplay);
}

} // namespace st::app
