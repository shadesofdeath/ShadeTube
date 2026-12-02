// Genres, the app side (see GenreLookup.h).
#include "app/GenreLookup.h"

#include "app/AppContext.h"
#include "app/Genres.h"
#include "app/LocalLibrary.h"
#include "app/SettingsWidgets.h"
#include "app/Source.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "musicbrainz/MusicBrainz.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <unordered_set>

namespace st::app::genrelookup {

namespace {

constexpr int64_t kStartDelayMs = 60'000;     // the first lookups wait for the start's own traffic
constexpr int64_t kEveryMs = 20'000;          // one artist at a time, this far apart
constexpr int64_t kBackoffMs = 5 * 60'000;    // after a failed lookup (offline, MusicBrainz busy)
constexpr int64_t kKeep = 180 * 86'400;       // an answer
constexpr int64_t kKeepNone = 30 * 86'400;    // "none found"
constexpr int64_t kSaveEveryMs = 5 * 60'000;
constexpr size_t kMaxQueue = 2'000;
constexpr size_t kLikedArtists = 200;         // the most liked artists queued at start

struct State {
    genres::ArtistGenres store;
    bool storeLoaded = false;
    bool dirty = false;
    int64_t savedMs = 0;
    std::deque<catalog::ArtistRef> queue;
    std::unordered_set<std::string> queued;   // store keys in the queue
    bool busy = false;
    int64_t nextMs = 0;
    bool seeded = false;                      // the Library's artists were queued
    std::shared_ptr<const Snapshot> snap = std::make_shared<Snapshot>();
    bool rebuildPosted = false;               // a new snapshot is due (housekeeping builds it)
    uint64_t localGen = ~0ull;
    uint64_t revision = 1;
    Lifetime life;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
};

State& state() {
    static State s;
    return s;
}

std::filesystem::path storeFile() { return paths::appData() / L"artist-genres.json"; }

int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool enabled() { return Settings::get().genreLookup; }

bool isMbid(const std::string& id) {
    return id.size() == 36 && id[8] == '-' && id[13] == '-' && id[18] == '-' && id[23] == '-';
}

// The local files' genres: per track, and per artist name (the 3 most common over their files).
void addLocal(Snapshot& s) {
    auto& lib = LocalLibrary::get();
    const auto entries = lib.sharedEntries();
    const auto& tracks = lib.tracks();
    if (!entries || entries->size() != tracks.size()) return;
    std::unordered_map<std::string, std::vector<std::vector<std::string>>> byArtist;
    for (size_t i = 0; i < tracks.size(); ++i) {
        const auto& g = (*entries)[i].genres;
        if (g.empty()) continue;
        s.localTracks[tracks[i].id] = g;
        std::unordered_set<std::string> seen;
        for (const auto& a : tracks[i].artists)
            if (const std::string k = genres::ArtistGenres::nameKey(a.name); !k.empty() && seen.insert(k).second)
                byArtist[k].push_back(g);
        if (const std::string k = genres::ArtistGenres::nameKey((*entries)[i].albumArtist); !k.empty() && seen.insert(k).second)
            byArtist[k].push_back(g);
    }
    for (auto& [k, items] : byArtist) {
        std::vector<std::string> top;
        for (const auto& c : genres::aggregate(items, 1, 3)) top.push_back(c.label);
        if (!top.empty()) s.localArtists.emplace(k, std::move(top));
    }
}

void notify() {
    auto& l = state().listeners;
    std::erase_if(l, [](const auto& e) { return e.first.expired(); });
    const auto copy = l;
    for (const auto& [ref, fn] : copy)
        if (!ref.expired() && fn) fn();
}

void rebuildSnapshot() {
    auto& s = state();
    s.rebuildPosted = false;
    auto snap = std::make_shared<Snapshot>();
    addLocal(*snap);
    for (const auto& [k, e] : s.store.entries())
        if (!e.genres.empty()) snap->musicBrainz.emplace(k, e.genres);
    snap->revision = ++s.revision;
    s.snap = std::move(snap);
    notify();
}

// Changes come in bursts (a scan, several answers): one snapshot at the next housekeeping tick.
void rebuildSoon() { state().rebuildPosted = true; }

void saveSoon(bool now) {
    auto& s = state();
    if (!s.dirty || (!now && steadyMs() - s.savedMs < kSaveEveryMs)) return;
    s.dirty = false;
    s.savedMs = steadyMs();
    auto copy = std::make_shared<genres::ArtistGenres>(s.store);
    if (now) {
        copy->save(storeFile());
        return;
    }
    async(Priority::Low, s.life.ref(), [copy] { copy->save(storeFile()); }, [](Result<Unit>) {});
}

// The Library's artists, its albums' artists and the most liked artists (once, after the start delay).
void seed() {
    auto& s = state();
    s.seeded = true;
    std::vector<catalog::ArtistRef> want;
    auto& lib = ctx().library;
    if (source::loggedIn() && ctx().session) {
        const auto& snap = ctx().session->library();
        for (const auto& a : snap.artists) want.push_back({a.id, a.name});
        for (const auto& al : snap.albums)
            if (!al.artists.empty()) want.push_back(al.artists[0]);
    }
    for (const auto& a : lib.artists()) want.push_back({a.id, a.name});
    for (const auto& al : lib.albums())
        if (!al.artists.empty()) want.push_back(al.artists[0]);
    std::map<std::string, std::pair<int, catalog::ArtistRef>> liked;
    for (const auto& t : lib.liked())
        if (!t.artists.empty() && !t.artists[0].name.empty()) {
            auto& e = liked[genres::ArtistGenres::nameKey(t.artists[0].name)];
            ++e.first;
            e.second = t.artists[0];
        }
    std::vector<std::pair<int, catalog::ArtistRef>> ranked;
    for (auto& [k, e] : liked) ranked.push_back(e);
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < ranked.size() && i < kLikedArtists; ++i) want.push_back(ranked[i].second);
    genrelookup::want(want);
    ST_LOG_INFO("genres", "{} artists queued for MusicBrainz genres ({} known)", s.queue.size(), s.store.size());
}

void lookupNext() {
    auto& s = state();
    while (!s.queue.empty()) {
        catalog::ArtistRef a = s.queue.front();
        s.queue.pop_front();
        s.queued.erase(genres::ArtistGenres::keyOf(a));
        const int64_t now = unixNow();
        if (s.store.fresh(a, now, kKeepNone)) continue;   // answered meanwhile (by name)
        s.busy = true;
        const std::string mbid = isMbid(a.id) ? a.id : std::string();
        async(Priority::Low, s.life.ref(), [mbid, name = a.name] { return mb::artistGenres(mbid, name); },
              [a](Result<mb::ArtistGenres> r) {
                  auto& s = state();
                  s.busy = false;
                  if (!r) {
                      ST_LOG_DEBUG("genres", "MusicBrainz genres of {} failed: {}", a.name, r.errorMessage());
                      s.nextMs = steadyMs() + kBackoffMs;
                      return;
                  }
                  const int64_t now = unixNow();
                  // An answer by name serves every credit of that name; an MBID gets it too.
                  s.store.set({"", a.name}, r->genres, now, "musicbrainz");
                  if (!r->mbid.empty()) s.store.set({r->mbid, a.name}, r->genres, now, "musicbrainz");
                  if (!a.id.empty() && a.id != r->mbid) s.store.set(a, r->genres, now, "musicbrainz");
                  s.dirty = true;
                  if (!r->genres.empty()) rebuildSoon();
              });
        return;
    }
}

void housekeeping() {
    auto& s = state();
    if (!s.storeLoaded) return;
    if (LocalLibrary::get().generation() != s.localGen) {   // a scan / tag edit: the local genres again
        s.localGen = LocalLibrary::get().generation();
        rebuildSoon();
    }
    if (s.rebuildPosted) rebuildSnapshot();
    saveSoon(false);
    if (!enabled() || s.busy || steadyMs() < s.nextMs) return;
    if (!s.seeded) {
        seed();
        return;
    }
    if (s.queue.empty()) return;
    s.nextMs = steadyMs() + kEveryMs;
    lookupNext();
}

} // namespace

std::vector<std::string> Snapshot::ofArtist(const catalog::ArtistRef& a) const {
    const std::string nk = genres::ArtistGenres::nameKey(a.name);
    if (!nk.empty())
        if (const auto it = localArtists.find(nk); it != localArtists.end()) return it->second;
    if (!a.id.empty())
        if (const auto it = musicBrainz.find(a.id); it != musicBrainz.end()) return it->second;
    if (!nk.empty())
        if (const auto it = musicBrainz.find(nk); it != musicBrainz.end()) return it->second;
    return {};
}

std::vector<std::string> Snapshot::ofTrack(const catalog::Track& t) const {
    if (!localTracks.empty() && t.id.rfind("local:", 0) == 0)
        if (const auto it = localTracks.find(t.id); it != localTracks.end()) return it->second;
    for (const auto& a : t.artists)
        if (auto g = ofArtist(a); !g.empty()) return g;
    return {};
}

std::shared_ptr<const Snapshot> snapshot() { return state().snap; }
std::vector<std::string> ofTrack(const catalog::Track& t) { return state().snap->ofTrack(t); }
std::vector<std::string> ofArtist(const catalog::ArtistRef& a) { return state().snap->ofArtist(a); }
uint64_t revision() { return state().snap->revision; }

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { state().listeners.emplace_back(std::move(owner), std::move(fn)); }

void want(const std::vector<catalog::ArtistRef>& artists) {
    auto& s = state();
    // Before the store is read nothing is known yet: the asker asks again when the first snapshot comes (subscribe).
    if (!enabled() || !s.storeLoaded) return;
    const int64_t now = unixNow();
    for (const auto& a : artists) {
        if (a.name.empty() || s.queue.size() >= kMaxQueue) continue;
        const std::string k = genres::ArtistGenres::keyOf(a);
        if (k.empty() || s.queued.contains(k)) continue;
        if (const auto* e = s.store.find(a); e && s.store.fresh(a, now, e->genres.empty() ? kKeepNone : kKeep)) continue;
        if (s.snap->localArtists.contains(genres::ArtistGenres::nameKey(a.name))) continue;   // the files' tags know
        s.queued.insert(k);
        s.queue.push_back(a);
    }
}

size_t knownArtists() {
    size_t n = 0;
    for (const auto& [k, e] : state().store.entries())
        if (!e.genres.empty() && k.rfind("n:", 0) == 0) ++n;
    return n;
}

void init() {
    auto& s = state();
    s.nextMs = steadyMs() + kStartDelayMs;
    async(Priority::Low, s.life.ref(),
          [] {
              auto store = std::make_shared<genres::ArtistGenres>();
              store->load(storeFile());
              return store;
          },
          [](Result<std::shared_ptr<genres::ArtistGenres>> r) {
              auto& s = state();
              if (r && *r) s.store = std::move(**r);
              s.storeLoaded = true;
              ST_LOG_INFO("genres", "{} artist genre answers", s.store.size());
              s.localGen = LocalLibrary::get().generation();
              rebuildSnapshot();
          });
    ctx().housekeepingHooks.push_back([] { housekeeping(); });
    // The playing song's artist: what is listened to gets its genres first.
    ctx().trackChangedHooks.push_back([](const catalog::Track& t) {
        if (!t.artists.empty() && t.id.rfind("local:", 0) != 0) {
            const size_t before = state().queue.size();
            want({t.artists[0]});
            // To the front: it is wanted now.
            if (state().queue.size() > before) std::rotate(state().queue.begin(), state().queue.end() - 1, state().queue.end());
        }
    });
    ctx().persistHooks.push_back([] {
        auto& s = state();
        s.life.renew();   // a lookup in flight is dropped (asked again later)
        s.busy = false;
        saveSoon(true);
    });
}

void buildSettingsRows(ui::Column* c, const std::function<void()>&) {
    const size_t known = knownArtists();
    std::wstring desc = tr(L"Kitaplığındaki sanatçıların türlerini arka planda MusicBrainz'den öğrenir (dakikada birkaç "
                           L"sanatçı). Kitaplık'taki tür çipleri, şarkı listelerinde \"tür:\" araması ve kurallı listelerin "
                           L"Tür alanı bunları kullanır; yerel dosyaların tür etiketi her zaman kullanılır. Spotify ve "
                           L"YouTube Music tür bilgisi vermiyor.");
    if (known > 0) desc += L"\n" + i18n::plural(L"{} sanatçının türü biliniyor", static_cast<int64_t>(known));
    settingsToggle(c, tr(L"Türleri MusicBrainz'den öğren"), desc, Settings::get().genreLookup, [](bool v) {
        Settings::get().genreLookup = v;
        auto& s = state();
        if (!v) {
            s.queue.clear();
            s.queued.clear();
        } else {
            s.seeded = false;   // queue the Library again
        }
    });
}

} // namespace st::app::genrelookup
