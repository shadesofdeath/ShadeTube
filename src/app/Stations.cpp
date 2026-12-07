// Radio builder: the stations' store and the engine that turns a station into an endless queue (see Stations.h).
#include "app/Stations.h"

#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/Blacklist.h"
#include "app/CatalogMatch.h"
#include "app/InternetRadio.h"
#include "app/ListenStats.h"
#include "app/LocalLibrary.h"
#include "app/Scrobbler.h"
#include "app/SmartMix.h"
#include "app/Source.h"
#include "app/Taste.h"
#include "catalog/TrackKind.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "musicbrainz/LbRadio.h"
#include "musicbrainz/MusicBrainz.h"
#include "player/Player.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace st::app::stations {

using catalog::Track;
namespace lb = mb::lbradio;
using json = nlohmann::json;

namespace {

constexpr size_t kMaxDiscovery = 250;   // recordings kept per station and fetch
constexpr int kMaxFamiliar = 400;
constexpr int kMaxRefreshes = 6;        // fresh discovery fetches per station and session

int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// ---- store ------------------------------------------------------------------------------------------------------------

struct Store {
    std::vector<Station> list;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> subs;
    int counter = 0;
};
Store& store() {
    static Store s;
    return s;
}

std::filesystem::path storeFile() { return accounts::file(L"stations.json"); }

void sortList() {
    std::stable_sort(store().list.begin(), store().list.end(), [](const Station& a, const Station& b) {
        return std::max(a.playedAt, a.createdAt) > std::max(b.playedAt, b.createdAt);
    });
}

void notifyAll() {
    auto& subs = store().subs;
    std::erase_if(subs, [](const auto& s) { return s.first.expired(); });
    const auto copy = subs;
    for (const auto& [ref, fn] : copy)
        if (!ref.expired()) fn();
}

void write() {
    const std::filesystem::path file = storeFile();
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const std::filesystem::path tmp = file.wstring() + L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            ST_LOG_WARN("stations", "can't write {}", file.string());
            return;
        }
        f << toJson(store().list).dump(-1, ' ', false, json::error_handler_t::replace);
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec) ST_LOG_WARN("stations", "can't replace {}: {}", file.string(), ec.message());
}

void load() {
    store().list.clear();
    std::ifstream f(storeFile(), std::ios::binary);
    if (f) {
        const json j = json::parse(f, nullptr, false);
        store().list = fromJson(j);
    }
    sortList();
    notifyAll();
}

Station* findMutable(const std::string& id) {
    for (auto& s : store().list)
        if (s.id == id) return &s;
    return nullptr;
}

// ---- fetching (worker threads) ----------------------------------------------------------------------------------------

struct Discovery {
    std::vector<lb::Recording> recordings;
    std::vector<std::pair<size_t, std::string>> mbids;   // seed index -> the artist MBID found for it
    bool viaExplore = false;
    bool failed = false;
    std::string error;
};

// The seed's artist in MusicBrainz: the hit whose folded name is the seed's, else the first hit.
std::string findArtistMbid(const std::string& name) {
    const auto hits = mb::searchArtists(name, 5);
    const std::string want = smartmix::foldName(name);
    for (const auto& a : hits)
        if (smartmix::foldName(a.name) == want) return a.id;
    return hits.empty() ? std::string{} : hits.front().id;
}

Discovery fetchDiscovery(const Station& s, const std::string& token, bool fresh, const Lifetime::Ref& guard) {
    Discovery d;
    const YoutubeExplode::CancellationToken ct;
    try {
        std::vector<std::string> artistMbids, artistNames, tags;
        for (size_t i = 0; i < s.seeds.size(); ++i) {
            const Seed& seed = s.seeds[i];
            if (seed.kind == SeedKind::Tag || seed.kind == SeedKind::Mood) {
                tags.push_back(seed.name);
                continue;
            }
            const std::string name = seed.kind == SeedKind::Artist ? seed.name : seed.artist;
            std::string mbid = !seed.mbid.empty() ? seed.mbid : seed.kind == SeedKind::Artist && isMbid(seed.id) ? seed.id : "";
            if (mbid.empty() && !name.empty()) {
                if (guard.expired()) return d;
                try {
                    mbid = findArtistMbid(name);
                } catch (const mb::ApiError& e) {
                    ST_LOG_WARN("stations", "artist lookup for a seed failed: {}", e.what());
                }
                if (!mbid.empty()) d.mbids.push_back({i, mbid});
            }
            if (!name.empty()) artistNames.push_back(name);
            if (!mbid.empty() && std::find(artistMbids.begin(), artistMbids.end(), mbid) == artistMbids.end())
                artistMbids.push_back(mbid);
        }
        const lb::Mode mode = lb::modeFor(s.discovery);
        // A connected ListenBrainz account: LB Radio itself, from the prompt.
        if (!token.empty() && !guard.expired()) {
            std::vector<lb::PromptTerm> terms;
            for (const auto& n : artistNames) terms.push_back({lb::PromptTerm::Kind::Artist, n});
            for (const auto& t : tags) terms.push_back({lb::PromptTerm::Kind::Tag, t});
            if (const std::string p = lb::prompt(terms); !p.empty()) {
                try {
                    auto r = lb::explore(p, mode, token, ct);
                    if (r.size() >= 10) {
                        d.recordings = std::move(r);
                        d.viaExplore = true;
                    }
                } catch (const std::exception& e) {
                    ST_LOG_WARN("stations", "LB Radio prompt failed, using its blocks: {}", e.what());
                }
            }
        }
        // The public blocks: each artist's radio and the tags' radio, taking turns.
        if (!d.viaExplore) {
            std::vector<std::vector<lb::Recording>> lists;
            const int similar = artistMbids.size() <= 1 ? 8 : artistMbids.size() <= 3 ? 5 : 3;
            for (const auto& mbid : artistMbids) {
                if (guard.expired()) return d;
                try {
                    lists.push_back(lb::artistRadio(mbid, mode, similar, 4, fresh, ct));
                } catch (const mb::ApiError& e) {
                    ST_LOG_WARN("stations", "artist radio failed: {}", e.what());
                }
            }
            if (!tags.empty() && !guard.expired()) {
                try {
                    lists.push_back(lb::tagRadio(tags, mode, false, 150, fresh, ct));
                } catch (const mb::ApiError& e) {
                    ST_LOG_WARN("stations", "tag radio failed: {}", e.what());
                }
            }
            std::unordered_set<std::string> seen;
            for (size_t round = 0;; ++round) {
                bool any = false;
                for (auto& list : lists)
                    if (round < list.size()) {
                        any = true;
                        if (seen.insert(list[round].mbid).second) d.recordings.push_back(std::move(list[round]));
                    }
                if (!any) break;
            }
        }
        if (d.recordings.size() > kMaxDiscovery) d.recordings.resize(kMaxDiscovery);
        if (guard.expired()) return d;
        lb::recordingMetadata(d.recordings, s.hasEra(), ct);
        std::erase_if(d.recordings, [](const lb::Recording& r) { return !r.named(); });
    } catch (const std::exception& e) {
        d.failed = true;
        d.error = e.what();
    }
    return d;
}

// The batch's discovery songs in the active catalog (MusicBrainz keeps the recordings; a song the catalog doesn't have
// stays the recording: MatchService finds it by name when it plays).
std::vector<Track> resolveBatch(MixResult batch, std::unordered_map<std::string, std::string> isrcs, source::Catalog cat,
                                spotify::Api* api, const Lifetime::Ref& guard) {
    if (cat == source::Catalog::MusicBrainz || guard.expired()) return std::move(batch.tracks);
    std::vector<svc::Song> songs;
    std::vector<size_t> at;
    for (size_t i = 0; i < batch.tracks.size(); ++i) {
        if (!batch.fromDiscovery[i]) continue;
        const Track& t = batch.tracks[i];
        svc::Song s;
        s.title = t.name;
        for (const auto& a : t.artists) s.artists.push_back(a.name);
        s.album = t.album.name;
        s.durationMs = t.durationMs;
        if (const auto it = isrcs.find(t.id); it != isrcs.end()) s.isrc = it->second;
        s.serviceId = t.id;
        songs.push_back(std::move(s));
        at.push_back(i);
    }
    if (songs.empty()) return std::move(batch.tracks);
    catmatch::Counters counters;
    const YoutubeExplode::CancellationToken ct;
    bool interrupted = false;
    const auto results = catmatch::matchAll(songs, cat == source::Catalog::Spotify ? catmatch::Catalog::Spotify : catmatch::Catalog::YouTubeMusic,
                                            cat == source::Catalog::Spotify ? api : nullptr, counters, ct, &interrupted);
    for (size_t k = 0; k < results.size() && k < at.size(); ++k)
        if (results[k].found) batch.tracks[at[k]] = results[k].track;
    ST_LOG_INFO("stations", "{} of {} new songs found in {}", counters.found.load(), songs.size(),
                toUtf8(catmatch::catalogName(cat == source::Catalog::Spotify ? catmatch::Catalog::Spotify : catmatch::Catalog::YouTubeMusic)));
    return std::move(batch.tracks);
}

// ---- the engine (UI thread) -------------------------------------------------------------------------------------------

// A station's discovery pool for this session (per definition): what LB Radio brought, its ISRCs, how often it was
// fetched fresh.
struct Pool {
    std::string key;
    std::vector<Candidate> discovery;
    std::unordered_map<std::string, std::string> isrcs;
    int refreshes = 0;
};
std::unordered_map<std::string, Pool> g_pools;

struct Run {
    Lifetime life;               // renewed per request: an older one is dropped
    bool inFlight = false;
    std::string stationId;
};
Run g_run;

player::PlayContext contextOf(const Station& s) {
    return {"station:" + s.id, i18n::format(tr(L"{} radyosu"), {displayName(s)})};
}

std::string lbToken() {
    auto* sc = ctx().scrobbler;
    return sc && sc->listenbrainzConnected() ? sc->listenbrainzToken() : std::string{};
}

// A picked song as a track: the user's own copy when the library has it (its cover, length, album), else what the pick
// knows (title, artist, cover).
Track seedTrack(const Seed& seed) {
    for (const auto& t : ctx().library.liked())
        if (t.id == seed.id) return t;
    for (const auto& h : ctx().library.history())
        if (h.track.id == seed.id) return h.track;
    Track t;
    t.id = seed.id;
    t.name = seed.name;
    t.artists = {{"", seed.artist}};
    if (isMbid(seed.mbid)) t.artists.front().id = seed.mbid;
    if (!seed.image.empty()) t.album.images = {{seed.image, 0, 0}};
    return t;
}

// The user's songs by the artists the station is about (its seeds' and the discovery's): seed songs first, then liked
// songs, the history, everything ever played, local files.
std::vector<Candidate> familiarPool(const Station& s, const std::vector<Candidate>& discovery) {
    std::unordered_set<std::string> artists;
    for (const auto& seed : s.seeds) {
        if (seed.kind == SeedKind::Artist) artists.insert(smartmix::foldName(seed.name));
        if (seed.kind == SeedKind::Track && !seed.artist.empty()) artists.insert(smartmix::foldName(seed.artist));
    }
    for (const auto& c : discovery)
        for (const auto& a : c.track.artists) artists.insert(smartmix::foldName(a.name));
    artists.erase(std::string{});
    std::vector<Candidate> out;
    std::unordered_set<std::string> ids;
    auto add = [&](const Track& t, bool always) {
        if (static_cast<int>(out.size()) >= kMaxFamiliar || t.id.empty() || t.name.empty() || t.artists.empty()) return;
        if (radio::isStationId(t.id) || catalog::isPodcastId(t.id)) return;
        bool fits = always;
        for (const auto& a : t.artists) fits = fits || artists.contains(smartmix::foldName(a.name));
        if (fits && ids.insert(t.id).second) out.push_back({t, 0});
    };
    for (const auto& seed : s.seeds)
        if (seed.kind == SeedKind::Track && !seed.id.empty()) add(seedTrack(seed), true);
    for (const auto& t : ctx().library.liked()) add(t, false);
    for (const auto& h : ctx().library.history()) add(h.track, false);
    for (const auto& t : listenStats().tracks()) add(ListenStats::toCatalog(t), false);
    for (const auto& t : LocalLibrary::get().tracks()) add(t, false);
    return out;
}

void finishBatch(const std::string& stationId, bool starting, uint64_t generation, std::vector<Track> tracks);

// A pool in the taste model's order (its own order is one of the features); each song keeps its year.
std::vector<Candidate> tastePool(const std::vector<Candidate>& pool, taste::Source source, double discovery) {
    if (pool.size() < 2 || !taste::enabled()) return pool;
    std::vector<Track> tracks;
    tracks.reserve(pool.size());
    std::unordered_map<std::string, std::vector<size_t>> at;   // id (or folded name) -> places in the pool
    auto keyOf = [](const Track& t) { return t.id.empty() ? smartmix::trackKey(t) : t.id; };
    for (size_t i = 0; i < pool.size(); ++i) {
        tracks.push_back(pool[i].track);
        at[keyOf(pool[i].track)].push_back(i);
    }
    const auto ordered = taste::rerank(std::move(tracks), source, {.discovery = discovery, .diversity = 0.15f});
    std::vector<Candidate> out;
    out.reserve(pool.size());
    std::vector<bool> used(pool.size(), false);
    for (const auto& t : ordered) {
        auto it = at.find(keyOf(t));
        if (it == at.end()) continue;
        for (size_t i : it->second)
            if (!used[i]) {
                used[i] = true;
                out.push_back(pool[i]);
                break;
            }
    }
    for (size_t i = 0; i < pool.size(); ++i)   // what the model left out (a duplicate song): after the rest
        if (!used[i]) out.push_back(pool[i]);
    return out;
}

// Mixes a batch from the pool and finds its new songs in the active catalog.
void mixAndResolve(const std::string& stationId, bool starting, uint64_t generation) {
    auto* p = ctx().player;
    const Station* s = find(stationId);
    if (!p || !s) {
        g_run.inFlight = false;
        return;
    }
    Pool& pool = g_pools[stationId];
    MixInput in;
    // Öğrenen öneriler: both pools in the model's order, leaning as the station's knob says (mix() keeps the shares,
    // the era and the artist rules).
    in.discovery = tastePool(pool.discovery, taste::Source::Similar, s->discovery);
    in.familiar = tastePool(familiarPool(*s, pool.discovery), taste::Source::Familiar, s->discovery);
    in.knob = s->discovery;
    in.eraFrom = s->eraFrom;
    in.eraTo = s->eraTo;
    in.blocked = [](const Track& t) { return blacklist::isBlocked(t); };
    // Out: what the queue holds (a station never repeats itself within its queue).
    auto queued = std::make_shared<smartmix::Exclusions>();
    if (!starting)
        for (const auto& t : p->items()) queued->add(t);
    in.excluded = [queued](const Track& t) { return queued->contains(t); };
    in.count = starting ? kFirstBatch : kNextBatch;
    in.seed = smartmix::hash(stationId + std::to_string(unixNow()) + std::to_string(p->items().size()));
    MixResult batch = mix(in);
    // A station with a picked song starts with it (wherever the mix put it, whatever the knob says).
    if (starting)
        for (const auto& seed : s->seeds) {
            if (seed.kind != SeedKind::Track || seed.id.empty()) continue;
            Track first = seedTrack(seed);
            if (blacklist::isBlocked(first)) break;
            for (size_t i = 0; i < batch.tracks.size(); ++i)
                if (batch.tracks[i].id == first.id) {
                    batch.tracks.erase(batch.tracks.begin() + static_cast<std::ptrdiff_t>(i));
                    batch.fromDiscovery.erase(batch.fromDiscovery.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
            batch.tracks.insert(batch.tracks.begin(), std::move(first));
            batch.fromDiscovery.insert(batch.fromDiscovery.begin(), false);
            break;
        }
    ST_LOG_INFO("stations", "batch: {} familiar + {} new (pool {} new songs)", batch.familiarCount, batch.discoveryCount,
                pool.discovery.size());
    if (batch.tracks.empty()) {
        g_run.inFlight = false;
        if (starting) toast(tr(L"Bu istasyon için şarkı bulunamadı. Başka sanatçılar ya da türler dene."), true);
        return;
    }
    spotify::Api* api = source::activeApi();
    const source::Catalog cat = source::active();
    async(Priority::High, g_run.life.ref(),
          [batch = std::move(batch), isrcs = pool.isrcs, cat, api, guard = g_run.life.ref()]() mutable {
              return resolveBatch(std::move(batch), std::move(isrcs), cat, api, guard);
          },
          [stationId, starting, generation](Result<std::vector<Track>> r) {
              g_run.inFlight = false;
              if (!r) return;
              finishBatch(stationId, starting, generation, std::move(*r));
          });
}

void finishBatch(const std::string& stationId, bool starting, uint64_t generation, std::vector<Track> tracks) {
    auto* p = ctx().player;
    const Station* s = find(stationId);
    if (!p || !s) return;
    // Another queue started meanwhile (or this station's queue isn't the active one any more): dropped.
    if (p->queueGeneration() != generation) {
        ST_LOG_INFO("stations", "batch dropped: another queue started");
        return;
    }
    if (!starting && p->context().uri != contextOf(*s).uri) return;
    // A block / a found song that turned out blocked in the catalog.
    std::erase_if(tracks, [](const Track& t) { return blacklist::isBlocked(t) || !t.playable || t.name.empty(); });
    if (tracks.empty()) {
        if (starting) toast(tr(L"Bu istasyon için şarkı bulunamadı. Başka sanatçılar ya da türler dene."), true);
        return;
    }
    if (starting) {
        p->playContext(std::move(tracks), 0, contextOf(*s));
        return;
    }
    const int n = p->extend(tracks);
    ST_LOG_INFO("stations", "appended {} songs", n);
}

// Fetches the pool when it is missing / stale / running low, then mixes.
void request(const std::string& stationId, bool starting) {
    auto* p = ctx().player;
    const Station* s = find(stationId);
    if (!p || !s) return;
    g_run.life.renew();
    g_run.inFlight = true;
    g_run.stationId = stationId;
    const uint64_t generation = p->queueGeneration();
    Pool& pool = g_pools[stationId];
    const std::string key = definitionKey(*s);
    // Left to play from the pool: songs not in the queue yet.
    size_t unused = 0;
    if (pool.key == key) {
        smartmix::Exclusions queued;
        if (!starting)
            for (const auto& t : p->items()) queued.add(t);
        for (const auto& c : pool.discovery) unused += queued.contains(c.track) ? 0 : 1;
    }
    const bool stale = pool.key != key || pool.discovery.empty();
    const bool low = !stale && unused < static_cast<size_t>(kNextBatch) && pool.refreshes < kMaxRefreshes;
    if (!stale && !low) {
        mixAndResolve(stationId, starting, generation);
        return;
    }
    const bool fresh = low;   // the cache gave this pool already: ask LB again
    ST_LOG_INFO("stations", "fetching {} ({} seeds, discovery {:.2f}{})", stationId, s->seeds.size(), s->discovery,
                fresh ? ", fresh" : "");
    async(Priority::High, g_run.life.ref(),
          [st = *s, token = lbToken(), fresh, guard = g_run.life.ref()] { return fetchDiscovery(st, token, fresh, guard); },
          [stationId, starting, generation, key, fresh](Result<Discovery> r) {
              Station* sm = findMutable(stationId);
              if (!r || !sm) {
                  g_run.inFlight = false;
                  return;
              }
              // Artist MBIDs found for seeds: saved, so the next start looks nothing up.
              bool changed = false;
              for (const auto& [index, mbid] : r->mbids)
                  if (index < sm->seeds.size() && sm->seeds[index].mbid.empty()) {
                      sm->seeds[index].mbid = mbid;
                      changed = true;
                  }
              if (changed) write();
              if (r->failed && r->recordings.empty()) {
                  ST_LOG_WARN("stations", "fetch failed: {}", r->error);
                  g_run.inFlight = false;
                  if (starting) toast(tr(L"Radyo yüklenemedi. Bağlantını kontrol edip tekrar dene."), true);
                  return;
              }
              Pool& pl = g_pools[stationId];
              if (pl.key != key) pl = Pool{key};
              if (fresh) ++pl.refreshes;
              std::unordered_set<std::string> have;
              for (const auto& c : pl.discovery) have.insert(c.track.id);
              for (const auto& rec : r->recordings) {
                  if (!have.insert(rec.mbid).second) continue;
                  pl.discovery.push_back({lb::toTrack(rec), rec.year});
                  if (!rec.isrcs.empty()) pl.isrcs[rec.mbid] = rec.isrcs.front();
              }
              ST_LOG_INFO("stations", "{}: {} new songs from LB Radio{}", stationId, r->recordings.size(),
                          r->viaExplore ? " (prompt)" : " (blocks)");
              mixAndResolve(stationId, starting, generation);
          });
}

} // namespace

// ---- store ------------------------------------------------------------------------------------------------------------

const std::vector<Station>& all() { return store().list; }

const Station* find(const std::string& id) { return findMutable(id); }

std::string save(Station s) {
    if (s.seeds.size() > static_cast<size_t>(kMaxSeeds)) s.seeds.resize(kMaxSeeds);
    s.discovery = std::clamp(s.discovery, 0.f, 1.f);
    if (Station* existing = s.id.empty() ? nullptr : findMutable(s.id)) {
        s.createdAt = existing->createdAt;
        s.playedAt = existing->playedAt;
        *existing = std::move(s);
        const std::string id = existing->id;
        g_pools.erase(id);   // its songs change with its definition
        sortList();
        write();
        notifyAll();
        return id;
    }
    if (static_cast<int>(store().list.size()) >= kMaxStations) return {};
    s.id = "st" + std::to_string(unixNow()) + std::to_string(++store().counter);
    s.createdAt = unixNow();
    const std::string id = s.id;
    store().list.push_back(std::move(s));
    sortList();
    write();
    notifyAll();
    return id;
}

void remove(const std::string& id) {
    const size_t before = store().list.size();
    std::erase_if(store().list, [&](const Station& s) { return s.id == id; });
    if (store().list.size() == before) return;
    g_pools.erase(id);
    write();
    notifyAll();
}

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { store().subs.emplace_back(std::move(owner), std::move(fn)); }

// ---- playing ----------------------------------------------------------------------------------------------------------

bool isStationContext(const std::string& uri) { return uri.rfind("station:", 0) == 0; }

void start(const std::string& id) {
    Station* s = findMutable(id);
    auto* p = ctx().player;
    if (!s || !p) return;
    s->playedAt = unixNow();
    sortList();
    write();
    notifyAll();
    toast(i18n::format(tr(L"“{}” radyosu hazırlanıyor…"), {displayName(*s)}));
    ST_LOG_INFO("stations", "start {}", id);
    request(id, true);
}

void queueLow(bool fromPlayer) {
    auto* p = ctx().player;
    if (!p || !p->current() || p->repeat() != RepeatMode::Off) return;
    if (!fromPlayer && p->status() == player::Status::Idle) return;   // an ended queue resumes only through the player
    const std::string uri = p->context().uri;
    if (!isStationContext(uri)) return;
    const std::string id = uri.substr(8);
    if (!find(id) || g_run.inFlight || p->remainingPlayable(3) > 2) return;
    ST_LOG_INFO("stations", "queue low: the next batch of {}", id);
    request(id, false);
}

void init() {
    setTagLabeler(&radio::genreLabel);   // "jazz" -> "Caz" (the Radyo page's genre names)
    load();
    ctx().accountEnterHooks.push_back([] {
        g_pools.clear();
        load();
    });
    ctx().accountLeaveHooks.push_back([] {
        g_run.life.renew();
        g_run.inFlight = false;
    });
    ctx().persistHooks.push_back([] {
        g_run.life.renew();
        g_run.inFlight = false;
    });
}

} // namespace st::app::stations

namespace st::app {
void initStations() { stations::init(); }
} // namespace st::app
