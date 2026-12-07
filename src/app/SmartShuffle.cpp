// Smart shuffle + "Geliştir": the recommendation pools, the queue top-up, the menus' actions and the settings row
// (see SmartShuffle.h).
#include "app/SmartShuffle.h"

#include "app/AppContext.h"
#include "app/Blacklist.h"
#include "app/Snooze.h"
#include "app/ContentFilter.h"
#include "app/Components.h"
#include "app/InternetRadio.h"
#include "app/LocalLibrary.h"
#include "app/SettingsWidgets.h"
#include "app/SmartMix.h"
#include "app/Source.h"
#include "app/Taste.h"
#include "catalog/TrackKind.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "musicbrainz/MusicBrainz.h"
#include "player/Player.h"
#include "spotify/Session.h"
#include "spotify/SpotifyApi.h"
#include "ytmusic/YtMusic.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace st::app::smartshuffle {

using catalog::Track;

namespace {

constexpr int64_t kPoolTtlMs = 30 * 60 * 1000;   // a collection's recommendations are fetched again after this
constexpr int64_t kBackoffMs = 10 * 60 * 1000;   // Spotify said 429: no radios for a while
constexpr size_t kMaxPools = 12;
constexpr size_t kSpotifySeeds = 3;              // song radios per collection
constexpr int kRadioTracks = 50;
constexpr size_t kMbArtists = 2;                 // most frequent MusicBrainz artists of the collection
constexpr int kSimilarPerArtist = 3;
constexpr int kTopPerArtist = 4;
constexpr size_t kLocalExtra = 30;               // local-library songs by the collection's artists
constexpr size_t kMinPool = 20;                  // fewer from Spotify: ask ListenBrainz too
constexpr size_t kLensBatch = 8;                 // Spotify picks whose metadata is fetched together
constexpr size_t kLensAhead = smartmix::kWindow / smartmix::kMinGap + 1;   // usable picks kept ready: one window's worth

struct Pool {
    std::vector<Track> tracks;
    int64_t fetchedAt = 0;
    bool loading = false;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> waiters;   // run when the fetch lands
};

struct Seeds {
    std::vector<std::string> spotify;       // spotify:track: URIs (song radios)
    std::vector<std::string> ytm;           // "yt:<video>" songs (YouTube Music song radios; no account needed)
    std::vector<std::string> artists;       // MusicBrainz artist ids (similar artists)
    std::vector<std::string> artistNames;   // folded first artists (local library)
};

struct Fetched {
    std::vector<Track> tracks;
    bool rateLimited = false;
};

std::unordered_map<std::string, Pool> g_pools;
std::unordered_map<std::string, smartmix::Exclusions> g_hidden;   // key -> "−" (and added) songs, this session
std::vector<std::pair<Lifetime::Ref, std::function<void()>>> g_listeners;
int64_t g_backoffUntil = 0;
Lifetime g_life;
bool g_syncPosted = false;
bool g_applying = false;
struct Planned {
    uint64_t gen = 0;
    int pos = -1;
    size_t size = 0;
} g_planned;   // the queue as it was last planned (nothing changed: nothing to plan)

// Spotify's own smart shuffle for one collection (logged in, smart shuffle on; spotify/Enhance.cpp): its picks in
// Spotify's order, their metadata fetched a batch at a time as the queue needs them. smartmix places them like any
// other recommendation.
struct Lens {
    uint64_t turnOn = 0;                      // the turn-on (g_turnOn) these picks belong to
    bool fetched = false, loading = false, hydrating = false;
    bool failed = false;                      // error, rate limit or no picks: recommend() until the next turn-on
    std::vector<spotify::Api::EnhancedItem> picks;
    std::unordered_map<std::string, Track> meta;   // by uri; an empty id = Spotify doesn't know the track
};
std::unordered_map<std::string, Lens> g_lens;
uint64_t g_turnOn = 0;     // switches to smart shuffle so far: each gets one reset + resolve per collection
std::string g_resetKey;    // the queue's collection when smart shuffle was turned on: its first resolve resets first

// What a worker brings back from Spotify.
struct LensAnswer {
    std::vector<spotify::Api::EnhancedItem> picks;
    std::vector<std::pair<std::string, Track>> tracks;   // hydration: uri -> metadata (empty id: unknown)
    int status = 0;                                      // the ApiError that stopped it (0 = none, -1 = another error)
};

void notifyListeners() {
    std::erase_if(g_listeners, [](const auto& l) { return l.first.expired(); });
    const auto listeners = g_listeners;   // a listener may subscribe / rebuild its page
    for (const auto& [ref, fn] : listeners)
        if (!ref.expired()) fn();
}

bool isMbid(const std::string& id) { return id.size() == 36 && id[8] == '-' && id.find(':') == std::string::npos; }

std::string contextKey(const std::string& uri) {
    if (uri == "liked") return "liked";
    if (uri.rfind("playlist:", 0) == 0) return uri.substr(9);
    return {};
}

bool notASong(const Track& t) { return radio::isStationId(t.id) || catalog::isPodcastId(t.id); }

// The key smart shuffle plans the queue under: its collection, else "queue:<context>" (an album, search results...).
std::string planningKey(const player::Player& p) {
    std::string key = contextKey(p.context().uri);
    return key.empty() ? "queue:" + p.context().uri : key;
}

Seeds seedsOf(const std::vector<Track>& collection, uint64_t seed) {
    Seeds s;
    std::vector<const Track*> spotify, ytmSongs;
    std::unordered_map<std::string, int> artistCount;
    std::unordered_set<std::string> names;
    for (const auto& t : collection) {
        if (t.recommended || notASong(t)) continue;
        if (t.id.rfind("spotify:track:", 0) == 0) spotify.push_back(&t);
        if (ytm::isTrackId(t.id)) ytmSongs.push_back(&t);
        if (t.artists.empty()) continue;
        if (isMbid(t.artists[0].id)) ++artistCount[t.artists[0].id];
        if (const std::string n = smartmix::foldName(t.artists[0].name); !n.empty() && names.size() < 40) names.insert(n);
    }
    if (!spotify.empty()) {   // spread over the list, starting somewhere that depends on the collection
        const size_t n = std::min(kSpotifySeeds, spotify.size());
        const size_t start = static_cast<size_t>(seed % spotify.size());
        for (size_t k = 0; k < n; ++k) s.spotify.push_back(spotify[(start + k * spotify.size() / n) % spotify.size()]->id);
    }
    if (!ytmSongs.empty()) {   // the same spread over its YouTube Music songs
        const size_t n = std::min(kSpotifySeeds, ytmSongs.size());
        const size_t start = static_cast<size_t>(seed % ytmSongs.size());
        for (size_t k = 0; k < n; ++k) s.ytm.push_back(ytmSongs[(start + k * ytmSongs.size() / n) % ytmSongs.size()]->id);
    }
    std::vector<std::pair<std::string, int>> ranked(artistCount.begin(), artistCount.end());
    std::sort(ranked.begin(), ranked.end(),
              [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    for (size_t k = 0; k < ranked.size() && k < kMbArtists; ++k) s.artists.push_back(ranked[k].first);
    s.artistNames.assign(names.begin(), names.end());
    return s;
}

// Worker thread. `guard` is checked before every request, so a fetch outliving the app stops at the next one.
Fetched fetchPool(spotify::Api* api, const Seeds& seeds, const Lifetime::Ref& guard) {
    Fetched f;
    if (api) {
        for (const auto& seed : seeds.spotify) {
            if (guard.expired()) return f;
            try {
                const std::string radio = api->radioPlaylist(seed);
                if (radio.empty() || guard.expired()) continue;
                for (auto& t : api->playlistTracks(radio, 0, kRadioTracks).items) f.tracks.push_back(std::move(t));
            } catch (const spotify::ApiError& e) {
                if (e.status == 429) {
                    f.rateLimited = true;
                    break;
                }
                if (e.status != 404) ST_LOG_WARN("smartshuffle", "song radio of {} failed: {}", seed, e.what());
            } catch (const std::exception& e) {
                ST_LOG_WARN("smartshuffle", "song radio of {} failed: {}", seed, e.what());
            }
        }
    }
    for (const auto& seed : seeds.ytm) {
        if (guard.expired()) return f;
        try {
            auto radio = ytm::radio(seed, kRadioTracks);
            for (size_t i = 1; i < radio.size(); ++i) f.tracks.push_back(std::move(radio[i]));   // [0] is the seed
        } catch (const std::exception& e) {
            ST_LOG_WARN("smartshuffle", "YouTube Music radio of {} failed: {}", seed, e.what());
        }
    }
    if (f.tracks.size() < kMinPool) {
        for (const auto& artist : seeds.artists) {
            if (guard.expired()) return f;
            try {
                int n = 0;
                for (const auto& similar : mb::similarArtists(artist, 8)) {
                    if (n++ >= kSimilarPerArtist || guard.expired()) break;
                    for (auto& t : mb::topTracksForArtist(similar.id, kTopPerArtist)) f.tracks.push_back(std::move(t));
                }
            } catch (const std::exception& e) {
                ST_LOG_WARN("smartshuffle", "similar artists of {} failed: {}", artist, e.what());
            }
        }
    }
    return f;
}

// UI thread: songs of the local library by the collection's artists.
std::vector<Track> localByArtists(const std::vector<std::string>& foldedNames) {
    std::vector<Track> out;
    if (foldedNames.empty()) return out;
    const std::unordered_set<std::string> names(foldedNames.begin(), foldedNames.end());
    for (const auto& t : LocalLibrary::get().tracks()) {
        if (out.size() >= kLocalExtra) break;
        if (!t.artists.empty() && names.contains(smartmix::foldName(t.artists[0].name))) out.push_back(t);
    }
    return out;
}

void prunePools() {
    while (g_pools.size() > kMaxPools) {
        auto oldest = g_pools.end();
        for (auto it = g_pools.begin(); it != g_pools.end(); ++it)
            if (!it->second.loading && (oldest == g_pools.end() || it->second.fetchedAt < oldest->second.fetchedAt)) oldest = it;
        if (oldest == g_pools.end()) return;
        g_pools.erase(oldest);
    }
}

// What a recommendation for `key` must not be: a song of the collection, or one hidden ("−") or added for the key.
smartmix::Exclusions exclusionsFor(const std::string& key, const std::vector<Track>& collection) {
    smartmix::Exclusions exclude;
    for (const auto& t : collection)
        if (!t.recommended) exclude.add(t);
    if (const auto it = g_hidden.find(key); it != g_hidden.end()) {
        exclude.ids.insert(it->second.ids.begin(), it->second.ids.end());
        exclude.keys.insert(it->second.keys.begin(), it->second.keys.end());
    }
    return exclude;
}

bool blockedPick(const Track& t) { return filters::keepOutOfPicks(t) || snooze::isSnoozed(t) || notASong(t); }

void deliver(const std::string& key, const std::vector<Track>& collection, const Lifetime::Ref& guard,
             const std::function<void(std::vector<Track>)>& done) {
    if (guard.expired()) return;
    const auto& pool = g_pools[key].tracks;
    auto recs = smartmix::candidates(pool, exclusionsFor(key, collection), blockedPick, smartmix::hash(key));
    // Öğrenen öneriler: the best fits first (the candidates' order is a seeded shuffle, not a ranking).
    recs = taste::rerank(std::move(recs), taste::Source::Radio, {.sourceOrder = false});
    done(std::move(recs));
}

void applyToQueue(uint64_t gen, std::vector<Track> recs) {
    auto* p = ctx().player;
    if (!p || p->queueGeneration() != gen || mode() != Mode::Smart || p->currentOrderIndex() < 0) return;
    smartmix::Exclusions queued;
    for (const auto& t : p->items()) queued.add(t);
    std::erase_if(recs, [&](const Track& t) { return queued.contains(t); });
    std::vector<bool> isRec;
    isRec.reserve(p->order().size());
    for (int item : p->order()) isRec.push_back(p->items()[item].recommended);
    const int pos = p->currentOrderIndex();
    const auto points = smartmix::insertionPoints(isRec, pos, smartmix::hash(p->context().uri, gen * 1000003ull + pos));
    const size_t n = std::min(points.size(), recs.size());
    g_applying = true;
    for (size_t k = n; k-- > 0;) p->insertAt(points[k], {recs[k]});   // from the last: earlier indices stay valid
    g_applying = false;
    g_planned = {gen, p->currentOrderIndex(), p->order().size()};
    if (n > 0) ST_LOG_DEBUG("smartshuffle", "{} recommendation(s) mixed into the queue", n);
}

void scheduleSync();

// The playlist Spotify's smart shuffle answers for `key` ("liked" -> the Liked Songs mirror), "" when there is none:
// logged out, or not a Spotify list (local lists, YouTube Music, albums, a queue of its own...).
std::string lensUri(const std::string& key) {
    if (!source::loggedIn()) return {};
    if (key == "liked") return spotify::Api::kLikedSongsMirror;
    if (key.rfind("spotify:playlist:", 0) == 0) return key;
    return {};
}

bool rateLimited(int status) {
    if (status != 429) return false;
    g_backoffUntil = steadyMs() + kBackoffMs;   // as recommend(): no Spotify recommendation requests for a while
    return true;
}

// Worker: the picks, after a reset (turning smart shuffle on) or a minus. A failed reset is logged and the resolve
// still goes (the picks are then the day's set); a failed minus stops there (the local hide has done its part).
LensAnswer resolveLens(spotify::Api* api, const std::string& uri, const std::string& signal, const std::string& uid,
                       const Lifetime::Ref& guard) {
    LensAnswer a;
    try {
        if (!signal.empty()) {
            try {
                api->sendEnhanceSignal(uri, signal, uid);
            } catch (const spotify::ApiError& e) {
                if (e.status == 429 || e.status == 401 || signal == "minus") throw;
                ST_LOG_WARN("smartshuffle", "Spotify {} for {} failed: {}", signal, uri, e.what());
            }
        }
        if (guard.expired()) return a;
        a.picks = spotify::Api::enhancedPicks(api->enhancedContext(uri));
    } catch (const spotify::ApiError& e) {
        a.status = e.status;
        if (e.status != 429) ST_LOG_WARN("smartshuffle", "Spotify smart shuffle of {} failed: {}", uri, e.what());
    } catch (const std::exception& e) {
        a.status = -1;
        ST_LOG_WARN("smartshuffle", "Spotify smart shuffle of {} failed: {}", uri, e.what());
    }
    return a;
}

// The first resolve of `key` in this turn-on (the collection playing when it was turned on resets first).
void fetchLens(const std::string& key, const std::string& uri, spotify::Api* api) {
    auto& lens = g_lens[key];
    lens.loading = true;
    const std::string signal = key == g_resetKey ? "reset" : "";
    if (!signal.empty()) g_resetKey.clear();
    async(Priority::Low, g_life.ref(), [api, uri, signal, stop = g_life.ref()] { return resolveLens(api, uri, signal, {}, stop); },
          [key, turnOn = g_turnOn](Result<LensAnswer> r) {
              const auto it = g_lens.find(key);
              if (it == g_lens.end() || it->second.turnOn != turnOn) return;   // turned off (and on) meanwhile
              auto& lens = it->second;
              lens.loading = false;
              lens.fetched = true;
              if (r) {
                  rateLimited(r->status);
                  lens.picks = std::move(r->picks);
              }
              lens.failed = lens.picks.empty();
              ST_LOG_INFO("smartshuffle", "{} Spotify smart shuffle pick(s) for {}{}", lens.picks.size(), key,
                          lens.failed ? ": the usual recommendations instead" : "");
              g_planned = {};
              scheduleSync();
          });
}

// Metadata for the next picks that have none yet (one batch through Api::track).
void hydrateLens(const std::string& key, spotify::Api* api) {
    auto& lens = g_lens[key];
    std::vector<std::string> uris;
    for (const auto& pick : lens.picks)
        if (!lens.meta.contains(pick.uri) && uris.size() < kLensBatch) uris.push_back(pick.uri);
    if (uris.empty()) return;
    lens.hydrating = true;
    async(Priority::Low, g_life.ref(),
          [api, uris, stop = g_life.ref()] {
              LensAnswer a;
              for (const auto& uri : uris) {
                  if (stop.expired()) break;
                  try {
                      a.tracks.emplace_back(uri, api->track(uri));
                  } catch (const spotify::ApiError& e) {
                      if (e.status == 429 || e.status == 401) {
                          a.status = e.status;
                          break;
                      }
                      a.tracks.emplace_back(uri, Track{});   // 404 & co.: this pick is skipped
                  } catch (const std::exception&) {
                      a.tracks.emplace_back(uri, Track{});
                  }
              }
              return a;
          },
          [key, turnOn = g_turnOn](Result<LensAnswer> r) {
              const auto it = g_lens.find(key);
              if (it == g_lens.end() || it->second.turnOn != turnOn) return;
              auto& lens = it->second;
              lens.hydrating = false;
              if (!r || r->status != 0) {
                  if (r) rateLimited(r->status);
                  lens.failed = true;   // what is queued stays; the rest comes from recommend()
              } else {
                  for (auto& [uri, t] : r->tracks) lens.meta[uri] = std::move(t);
              }
              g_planned = {};
              scheduleSync();
          });
}

// Smart shuffle with Spotify's own picks for `key`. False = not for this collection (or it failed, or its picks ran
// out): recommend() plans instead. True = planned, or waiting for Spotify (a planning pass follows the answer).
bool planLens(const std::string& key, const std::vector<Track>& own, uint64_t gen) {
    const std::string uri = lensUri(key);
    spotify::Api* api = uri.empty() || steadyMs() < g_backoffUntil ? nullptr : source::activeApi();
    if (!api) return false;
    auto& lens = g_lens[key];
    if (lens.turnOn != g_turnOn) lens = Lens{.turnOn = g_turnOn};   // a new turn-on starts over
    if (lens.failed) return false;
    if (!lens.fetched) {
        if (!lens.loading) fetchLens(key, uri, api);
        return true;
    }
    // Spotify's order, up to the first pick without metadata (the order stays Spotify's).
    std::vector<Track> ready;
    bool more = false;
    for (const auto& pick : lens.picks) {
        const auto it = lens.meta.find(pick.uri);
        if (it == lens.meta.end()) {
            more = true;
            break;
        }
        if (!it->second.id.empty()) ready.push_back(it->second);
    }
    auto recs = smartmix::inOrder(ready, exclusionsFor(key, own), blockedPick);
    smartmix::Exclusions queued;
    if (auto* p = ctx().player)
        for (const auto& t : p->items()) queued.add(t);
    std::erase_if(recs, [&](const Track& t) { return queued.contains(t); });
    if (recs.size() < kLensAhead && more && !lens.hydrating) hydrateLens(key, api);
    if (recs.empty()) return more || lens.hydrating;   // the next batch is on its way; none left: recommend()
    applyToQueue(gen, std::move(recs));
    return true;
}

// "−" on one of Spotify's picks: tell Spotify (minus), then one resolve for the new set.
void minusLens(const std::string& key, const Track& t) {
    if (mode() != Mode::Smart) return;
    const auto it = g_lens.find(key);
    if (it == g_lens.end() || it->second.turnOn != g_turnOn || !it->second.fetched) return;
    std::string uid;
    for (const auto& pick : it->second.picks)
        if (pick.uri == t.id) uid = pick.uid;
    const std::string uri = lensUri(key);
    spotify::Api* api = uid.empty() || uri.empty() || steadyMs() < g_backoffUntil ? nullptr : source::activeApi();
    if (!api) return;
    async(Priority::Low, g_life.ref(), [api, uri, uid, stop = g_life.ref()] { return resolveLens(api, uri, "minus", uid, stop); },
          [key, turnOn = g_turnOn](Result<LensAnswer> r) {
              const auto it = g_lens.find(key);
              if (!r || it == g_lens.end() || it->second.turnOn != turnOn) return;
              auto& lens = it->second;
              rateLimited(r->status);
              if (r->status != 0 || r->picks.empty()) return;   // the picks so far stay (minus the hidden one)
              lens.picks = std::move(r->picks);                 // the metadata fetched so far is kept by uri
              g_planned = {};
              scheduleSync();
          });
}

void syncQueue() {
    auto* p = ctx().player;
    if (!p || mode() != Mode::Smart) return;
    const Track* cur = p->current();
    if (!cur || notASong(*cur)) return;
    const uint64_t gen = p->queueGeneration();
    if (g_planned.gen == gen && g_planned.pos == p->currentOrderIndex() && g_planned.size == p->order().size()) return;
    std::vector<Track> own;
    for (const auto& t : p->items())
        if (!t.recommended && !notASong(t)) own.push_back(t);
    if (own.size() < 2) return;   // a lone song: nothing to fit around
    const std::string key = planningKey(*p);
    if (planLens(key, own, gen)) return;   // Spotify's own picks (logged in, a Spotify list)
    recommend(key, own, g_life.ref(), [gen](std::vector<Track> recs) { applyToQueue(gen, std::move(recs)); });
}

void scheduleSync() {
    if (g_syncPosted || g_applying) return;
    g_syncPosted = true;
    Dispatcher::post([] {
        g_syncPosted = false;
        syncQueue();
    });
}

} // namespace

// The player hook (initSmartShuffle): plan once the current event is over.
void playerChanged() { scheduleSync(); }

Mode mode() {
    auto* p = ctx().player;
    const bool on = p ? p->shuffle() : Settings::get().shuffle;
    if (!on) return Mode::Off;
    return Settings::get().smartShuffle ? Mode::Smart : Mode::Shuffle;
}

void setMode(Mode m) {
    const Mode before = mode();
    if (m == before) return;
    auto* p = ctx().player;
    if (before == Mode::Smart && p) p->dropRecommendations();
    auto& s = Settings::get();
    s.smartShuffle = m == Mode::Smart;
    s.markDirty();
    g_planned = {};
    g_lens.clear();   // Spotify's picks belong to one turn-on
    if (p) {
        const bool shuffleChanges = p->shuffle() != (m != Mode::Off);
        p->setShuffle(m != Mode::Off);
        if (!shuffleChanges && p->onChanged) p->onChanged();   // shuffle stays on: the buttons still show the mode
    }
    if (m == Mode::Smart) {
        ++g_turnOn;   // Spotify's picks are asked again (the playing list's after a reset: a new set)
        g_resetKey = queueCollectionKey();
        scheduleSync();
    }
}

void cycleMode() {
    const Mode m = mode();
    const Mode next = m == Mode::Off ? Mode::Shuffle : m == Mode::Shuffle ? Mode::Smart : Mode::Off;
    setMode(next);
    if (next == Mode::Smart) toast(tr(L"Akıllı karıştırma açık: listene uyan önerilen şarkılar araya karışır"));
}

std::wstring modeLabel(Mode m) {
    switch (m) {
    case Mode::Smart: return tr(L"Akıllı karıştırma");
    case Mode::Shuffle: return tr(L"Karıştır");
    default: return tr(L"Karıştır");
    }
}

bool enhanced(const std::string& key) {
    const auto& v = Settings::get().enhancedCollections;
    return !key.empty() && std::find(v.begin(), v.end(), key) != v.end();
}

void setEnhanced(const std::string& key, bool on) {
    if (key.empty() || enhanced(key) == on) return;
    auto& v = Settings::get().enhancedCollections;
    if (on) v.push_back(key);
    else std::erase(v, key);
    Settings::get().markDirty();
    notifyListeners();
}

void recommend(const std::string& key, const std::vector<Track>& collection, Lifetime::Ref guard,
               std::function<void(std::vector<Track>)> done) {
    auto& pool = g_pools[key];
    const int64_t now = steadyMs();
    const bool fresh = pool.fetchedAt > 0 && now - pool.fetchedAt < kPoolTtlMs;
    if (fresh && !pool.loading) {
        deliver(key, collection, guard, done);
        return;
    }
    pool.waiters.push_back({guard, [key, collection, guard, done] { deliver(key, collection, guard, done); }});
    if (pool.loading) return;
    pool.loading = true;
    const Seeds seeds = seedsOf(collection, smartmix::hash(key));
    spotify::Api* api = now < g_backoffUntil ? nullptr : source::activeApi();
    async(Priority::Low, g_life.ref(), [api, seeds, stop = g_life.ref()] { return fetchPool(api, seeds, stop); },
          [key, names = seeds.artistNames](Result<Fetched> r) {
              auto& pool = g_pools[key];
              pool.loading = false;
              std::vector<Track> tracks;
              if (r) {
                  tracks = std::move(r->tracks);
                  if (r->rateLimited) g_backoffUntil = steadyMs() + kBackoffMs;
              }
              for (auto& t : localByArtists(names)) tracks.push_back(std::move(t));
              ST_LOG_INFO("smartshuffle", "{} recommendation candidate(s) for {}", tracks.size(), key);
              pool.tracks = std::move(tracks);
              pool.fetchedAt = steadyMs();
              const auto waiters = std::move(pool.waiters);
              pool.waiters.clear();
              for (const auto& [ref, fn] : waiters)
                  if (!ref.expired()) fn();
              prunePools();
          });
}

void hide(const std::string& key, const Track& t) {
    auto* p = ctx().player;
    const std::string k = !key.empty() ? key : p ? planningKey(*p) : std::string();
    if (k.empty()) return;
    g_hidden[k].add(t);
    // Smart shuffle: the pick leaves the upcoming queue at once (whatever Spotify answers), and Spotify hears it.
    if (p && mode() == Mode::Smart && k == planningKey(*p)) {
        for (int i = static_cast<int>(p->order().size()) - 1; i > p->currentOrderIndex(); --i) {
            const Track& item = p->items()[p->order()[i]];
            if (item.recommended && item.id == t.id) p->removeAt(i);
        }
        minusLens(k, t);
    }
    notifyListeners();
}

bool isHidden(const std::string& key, const Track& t) {
    const auto it = g_hidden.find(key);
    return it != g_hidden.end() && it->second.contains(t);
}

std::string queueCollectionKey() {
    auto* p = ctx().player;
    return p ? contextKey(p->context().uri) : std::string();
}

bool canAdd(const std::string& key, const Track& t) {
    const std::string k = key.empty() ? queueCollectionKey() : key;
    if (k.empty() || notASong(t)) return false;
    if (k == "liked") return ctx().library.canLike(t.id) && !ctx().library.isLiked(t.id);
    if (source::loggedIn() && ctx().session) {
        const auto* pl = ctx().session->findPlaylist(k);
        return pl && pl->editable && t.id.rfind("spotify:track:", 0) == 0;
    }
    return ctx().library.playlist(k) != nullptr;
}

void add(const std::string& key, const Track& t) {
    const std::string k = key.empty() ? queueCollectionKey() : key;
    if (!canAdd(k, t)) return;
    Track own = t;
    own.recommended = false;
    if (k == "liked") {
        ctx().library.setLiked(own, true);
        toast(tr(L"Beğenilen Şarkılar'a eklendi"));
    } else {
        addToPlaylistWithToast(k, {own});
    }
    if (auto* p = ctx().player) p->clearRecommended(t.id);
    g_hidden[k].add(t);   // in the collection now: never offered again (a Spotify list reloads a moment later)
    notifyListeners();
}

void stop(const std::string& key) {
    const std::string queueKey = queueCollectionKey();
    const std::string k = key.empty() ? queueKey : key;
    if (!k.empty() && enhanced(k)) setEnhanced(k, false);
    if (key.empty() || k == queueKey) {
        if (mode() == Mode::Smart) setMode(Mode::Shuffle);
        else if (auto* p = ctx().player) p->dropRecommendations();
    }
    toast(tr(L"Öneriler kapatıldı"));
}

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { g_listeners.emplace_back(std::move(owner), std::move(fn)); }

namespace {
gfx::Text& badgeText() {
    static auto* text = new gfx::Text(toUpperTr(tr(L"Önerilen")), gfx::type::monoBadge);   // never freed: static exit
    return *text;
}
} // namespace

// The shared accent badge (app/Components badge::): outline + sparkle + "ÖNERİLEN".
float badgeWidth() { return badge::width(badgeText(), true); }

float drawBadge(gfx::Canvas& c, float x, float cy) { return badge::draw(c, x, cy, badgeText(), badge::Tone::Accent, "sparkle"); }

} // namespace st::app::smartshuffle

namespace st::app {

void initSmartShuffle() {
    ctx().playerChangedHooks.push_back([] { smartshuffle::playerChanged(); });
}

void buildSmartShuffleRows(ui::Column* c, const std::function<void()>&) {
    using smartshuffle::Mode;
    settingsToggle(c, tr(L"Akıllı karıştırma"),
                   tr(L"Karıştırma açıkken çalan listeye uyan önerilen şarkılar her 3-4 şarkıda bir araya karışır ve "
                      L"\"Önerilen\" işaretiyle görünür. Karıştır düğmesine ikinci kez basarak da açılır. Bağlıyken Spotify "
                      L"çalma listelerinde ve Beğenilen Şarkılar'da öneriler Spotify'ın kendi akıllı karıştırmasından gelir. "
                      L"Diğer listelerde Spotify şarkı radyolarından (bağlıyken), ListenBrainz'in benzer sanatçılarından ve "
                      L"yerel dosyalarından gelir."),
                   smartshuffle::mode() == Mode::Smart, [](bool v) {
                       const Mode m = smartshuffle::mode();
                       smartshuffle::setMode(v ? Mode::Smart : (m == Mode::Off ? Mode::Off : Mode::Shuffle));
                   });
}

} // namespace st::app
