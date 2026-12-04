// Sanatçı dünya haritası, the app side (see ArtistCountries.h).
#include "app/ArtistCountries.h"

#include "app/AppContext.h"
#include "app/PrivateSession.h"
#include "app/WorldMap.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "musicbrainz/MusicBrainz.h"
#include "ytmusic/YtMusic.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <unordered_set>

namespace st::app::countries {

namespace {

constexpr int64_t kEveryMs = 20'000;          // between lookups while the map is not on screen
constexpr int64_t kBackoffMs = 5 * 60'000;    // after a failed lookup (offline, MusicBrainz busy)
constexpr int64_t kSaveEveryMs = 60'000;
constexpr size_t kMaxQueue = 5'000;
constexpr size_t kChartArtists = 12;

struct State {
    worldmap::CountryStore store;
    bool loaded = false;
    bool dirty = false;
    bool changed = false;                     // a country changed since the listeners were told
    int64_t savedMs = 0;
    std::deque<catalog::ArtistRef> queue;
    std::unordered_set<std::string> queued;   // store keys in the queue
    bool busy = false;
    bool visible = false;                     // a map view is shown (shown > 0)
    int shown = 0;
    int64_t nextMs = 0;
    std::map<std::string, Discover> discovered;
    Lifetime life;                            // lookups (renewed when the app persists)
    Lifetime discoverLife;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
};

State& state() {
    static State s;
    return s;
}

std::filesystem::path storeFile() { return paths::appData() / L"artist-countries.json"; }

int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool isMbid(const std::string& id) {
    return id.size() == 36 && id[8] == '-' && id[13] == '-' && id[18] == '-' && id[23] == '-';
}

void notify() {
    auto& l = state().listeners;
    std::erase_if(l, [](const auto& e) { return e.first.expired(); });
    const auto copy = l;
    for (const auto& [ref, fn] : copy)
        if (!ref.expired() && fn) fn();
}

void saveSoon(bool now) {
    auto& s = state();
    if (!s.dirty || (!now && steadyMs() - s.savedMs < kSaveEveryMs)) return;
    s.dirty = false;
    s.savedMs = steadyMs();
    auto copy = std::make_shared<worldmap::CountryStore>(s.store);
    auto write = [copy] { copy->save(storeFile()); };
    if (now) write();
    else async(Priority::Low, s.life.ref(), write, [](Result<Unit>) {});
}

void lookupNext();

void answered(const catalog::ArtistRef& a, Result<mb::ArtistCountry> r) {
    auto& s = state();
    s.busy = false;
    if (!r) {
        ST_LOG_DEBUG("countries", "MusicBrainz country of {} failed: {}", a.name, r.errorMessage());
        s.nextMs = steadyMs() + kBackoffMs;
        return;
    }
    const uint64_t before = s.store.revision();
    s.store.set(a, {worldmap::mapCode(r->country), r->mbid, unixNow()});
    s.dirty = true;
    if (s.store.revision() != before) s.changed = true;
    // On screen: the next one right away (MusicBrainz' client keeps 1 request/s); else at the next tick that is due.
    if (s.visible && !privsession::active()) lookupNext();
}

void lookupNext() {
    auto& s = state();
    if (s.busy) return;
    while (!s.queue.empty()) {
        catalog::ArtistRef a = s.queue.front();
        s.queue.pop_front();
        s.queued.erase(worldmap::CountryStore::keyOf(a));
        if (s.store.fresh(a, unixNow())) continue;   // answered meanwhile (by name)
        s.busy = true;
        const std::string mbid = isMbid(a.id) ? a.id : std::string();
        async(Priority::Low, s.life.ref(), [mbid, name = a.name] { return mb::artistCountry(mbid, name); },
              [a](Result<mb::ArtistCountry> r) { answered(a, std::move(r)); });
        return;
    }
}

void housekeeping() {
    auto& s = state();
    if (!s.loaded) return;
    if (s.changed) {
        s.changed = false;
        notify();
    }
    saveSoon(false);
    if (s.busy || s.queue.empty() || privsession::active() || steadyMs() < s.nextMs) return;
    s.nextMs = steadyMs() + (s.visible ? 0 : kEveryMs);
    lookupNext();
}

} // namespace

std::string countryOf(const catalog::ArtistRef& a) {
    const auto* e = state().store.find(a);
    if (!e) return {};
    return e->country.empty() ? std::string("-") : e->country;
}

uint64_t revision() { return state().store.revision(); }

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { state().listeners.emplace_back(std::move(owner), std::move(fn)); }

void want(const std::vector<catalog::ArtistRef>& artists) {
    auto& s = state();
    // Before the store is read nothing is known: the map asks again when it is (subscribe).
    if (!s.loaded || privsession::active()) return;
    const int64_t now = unixNow();
    for (const auto& a : artists) {
        if (a.name.empty() || s.queue.size() >= kMaxQueue) continue;
        const std::string k = worldmap::CountryStore::keyOf(a);
        if (k.empty() || s.queued.contains(k) || s.store.fresh(a, now)) continue;
        s.queued.insert(k);
        s.queue.push_back(a);
    }
    if (s.visible && !s.busy && !s.queue.empty() && steadyMs() >= s.nextMs) lookupNext();
}

void mapShown(bool shown) {
    auto& s = state();
    s.shown = std::max(0, s.shown + (shown ? 1 : -1));
    const bool visible = s.shown > 0;
    if (s.visible == visible) return;
    s.visible = visible;
    // Back on screen: the next lookup now, unless it waits out a failure.
    if (visible && s.nextMs > steadyMs() && s.nextMs - steadyMs() <= kEveryMs) s.nextMs = steadyMs();
}

size_t pending() { return state().queue.size() + (state().busy ? 1 : 0); }
bool loaded() { return state().loaded; }

void discover(const std::string& code, Lifetime::Ref owner, std::function<void(Result<Discover>)> done) {
    auto& s = state();
    if (const auto it = s.discovered.find(code); it != s.discovered.end()) {
        done(Result<Discover>::success(it->second));
        return;
    }
    async(Priority::Normal, s.discoverLife.ref(),
          [code] {
              Discover d;
              d.code = code;
              const ytm::Charts charts = ytm::charts(code);
              if (!charts.global && !charts.artists.empty()) {
                  d.artists = charts.artists;
                  d.playlists = charts.playlists;
                  return d;
              }
              // No chart for this country: its artists on MusicBrainz, the most tagged first.
              d.musicBrainz = true;
              for (auto& a : mb::countryArtists(code, kChartArtists)) {
                  catalog::CardItem it;
                  it.kind = catalog::CardItem::Kind::Artist;
                  it.id = a.id;
                  it.title = a.name;
                  d.artists.push_back(std::move(it));
              }
              return d;
          },
          [owner, done = std::move(done)](Result<Discover> r) {
              if (r) state().discovered[r->code] = *r;
              else ST_LOG_INFO("countries", "charts failed: {}", r.errorMessage());
              if (!owner.expired()) done(std::move(r));
          });
}

const Discover* discovered(const std::string& code) {
    const auto& d = state().discovered;
    const auto it = d.find(code);
    return it == d.end() ? nullptr : &it->second;
}

void init() {
    auto& s = state();
    async(Priority::Low, s.life.ref(),
          [] {
              auto store = std::make_shared<worldmap::CountryStore>();
              store->load(storeFile());
              return store;
          },
          [](Result<std::shared_ptr<worldmap::CountryStore>> r) {
              auto& s = state();
              if (r && *r) s.store = std::move(**r);
              s.loaded = true;
              ST_LOG_INFO("countries", "{} artist country answers", s.store.size());
              notify();
          });
    ctx().housekeepingHooks.push_back([] { housekeeping(); });
    ctx().persistHooks.push_back([] {
        auto& s = state();
        s.life.renew();   // a lookup in flight is dropped (asked again later)
        s.busy = false;
        saveSoon(true);
    });
    // A private session adds nothing: what is queued waits until it ends.
}

} // namespace st::app::countries
