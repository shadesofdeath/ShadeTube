// The rule lists' cached collections (see RuleSources.h).
#include "app/RuleSources.h"

#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/CatalogJson.h"
#include "app/Source.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Utf.h"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include "app/WinCompat_linux.h"
#endif

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace st::app::rulesrc {

using json = nlohmann::json;
using catalog::Track;

namespace {

constexpr int64_t kGapMs = 1'500;                  // between two albums
constexpr int64_t kAlbumOldSec = 7 * 86'400;       // an album is fetched again after this
constexpr int64_t kFailWaitSec = 15 * 60;

struct State {
    bool wired = false, loaded = false, loading = false;
    uint32_t wanted = 0;
    std::vector<Collection> items;   // the index (every album fetched)
    std::unordered_map<std::string, int64_t> failedAt;
    int64_t nextAt = 0;              // steadyMs()
    bool fetching = false;
    std::string fetchingId;
    std::shared_ptr<YoutubeExplode::CancellationTokenSource> cts;   // the fetch in flight: the exit stops it
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
    bool notifyPosted = false;
    Lifetime life;                   // fetches and file work
};

State& state() {
    static State s;
    return s;
}

std::filesystem::path indexFile() { return accounts::file(L"rule-sources.json"); }
std::filesystem::path listDir() { return accounts::dataDir() / L"rule-sources"; }

std::string fileNameFor(const std::string& id) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : id) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, "%016llx.json", static_cast<unsigned long long>(h));
    return buf;
}

void notify() {
    auto& s = state();
    if (s.notifyPosted) return;
    s.notifyPosted = true;
    Dispatcher::post([] {
        auto& st = state();
        st.notifyPosted = false;
        std::erase_if(st.listeners, [](const auto& l) { return l.first.expired(); });
        const auto ls = st.listeners;
        for (const auto& [owner, fn] : ls)
            if (!owner.expired() && fn) fn();
    });
}

json indexJson() {
    json items = json::array();
    for (const auto& c : state().items)
        items.push_back({{"id", c.id},
                         {"kind", rules::sourceName(c.kind)},
                         {"name", c.name},
                         {"year", c.year},
                         {"file", toUtf8(c.file.filename().wstring())},
                         {"at", c.fetchedAt},
                         {"count", c.count}});
    return {{"v", 1}, {"items", std::move(items)}};
}

// A fetched collection's songs (fetched again when lost: no .old copy).
bool writeFile(const std::filesystem::path& file, const std::string& text) { return safefile::write(file, text, {.keepOld = false}); }

void saveIndex() {
    auto text = std::make_shared<std::string>(indexJson().dump(-1, ' ', false, json::error_handler_t::replace));
    async(Priority::Low, state().life.ref(),
          [text, file = indexFile(), ticket = safefile::ticket()] { safefile::write(file, *text, {.ticket = ticket}); },
          [](Result<Unit>) {});
}

void load() {
    auto& s = state();
    s.loading = true;
    async(
        Priority::Low, s.life.ref(),
        [file = indexFile(), dir = listDir()] {
            std::vector<Collection> out;
            // A damaged index is set aside and the previous copy loaded (core/SafeFile).
            const auto loaded = safefile::readJson(file, [](const json& j) { return j.is_object() && j.contains("items") && j["items"].is_array(); });
            if (!loaded) return out;
            const json& j = *loaded;
            for (const auto& x : j["items"]) {
                if (!x.is_object() || !x.contains("id") || !x["id"].is_string()) continue;
                Collection c;
                c.id = x["id"].get<std::string>();
                const std::string kind = x.contains("kind") && x["kind"].is_string() ? x["kind"].get<std::string>() : "";
                if (x.contains("name") && x["name"].is_string()) c.name = x["name"].get<std::string>();
                if (x.contains("year") && x["year"].is_number_integer()) c.year = x["year"].get<int>();
                if (x.contains("file") && x["file"].is_string()) c.file = dir / toWide(x["file"].get<std::string>());
                if (x.contains("at") && x["at"].is_number_integer()) c.fetchedAt = x["at"].get<int64_t>();
                if (x.contains("count") && x["count"].is_number_integer()) c.count = x["count"].get<int>();
                std::error_code ec;
                // An older version's Spotify collection (Liked Songs, a playlist, a "spotify:album:"): dropped with its
                // list.
                if (kind != "albums" || c.id.rfind("spotify:", 0) == 0) {
                    if (!c.file.empty()) std::filesystem::remove(c.file, ec);
                    continue;
                }
                c.kind = rules::Albums;
                if (c.file.empty() || !std::filesystem::exists(c.file, ec)) continue;   // its list is gone: fetched again
                out.push_back(std::move(c));
            }
            return out;
        },
        [](Result<std::vector<Collection>> r) {
            auto& st = state();
            st.loading = false;
            st.loaded = true;
            if (r) st.items = std::move(*r);
            ST_LOG_INFO("rules", "{} cached collection(s)", st.items.size());
            notify();
        });
}

Collection* find(const std::string& id) {
    for (auto& c : state().items)
        if (c.id == id) return &c;
    return nullptr;
}

// What should be cached now: the saved albums {id, name}. A "spotify:album:" (saved by an older version) has no catalog
// to fetch it from.
struct Want {
    std::string id;
    std::string name;
};

std::vector<Want> wantedNow() {
    std::vector<Want> out;
    if (!(state().wanted & rules::Albums)) return out;
    for (const auto& a : ctx().library.albums())
        if (!source::isSpotifyId(a.id)) out.push_back({a.id, a.name});
    return out;
}

bool due(const Want& w, int64_t now) {
    auto& s = state();
    if (const auto f = s.failedAt.find(w.id); f != s.failedAt.end() && now - f->second < kFailWaitSec) return false;
    const Collection* c = find(w.id);
    return !c || now - c->fetchedAt >= kAlbumOldSec;
}

struct Fetched {
    std::string name;
    int year = 0;
    std::vector<Track> tracks;
};

void trim(Track& t) {
    t.uid.clear();
    if (t.album.images.size() > 1) {
        const catalog::Image* best = catalog::pickImage(t.album.images, 300);
        catalog::Image keep = best ? *best : t.album.images.front();
        t.album.images = {std::move(keep)};
    }
}

// Worker: an album from the open catalog (source::album routes by id). `ct` stops it.
Fetched fetch(const Want& w, const YoutubeExplode::CancellationToken& ct) {
    Fetched f;
    catalog::Album a = source::album(w.id, ct);
    f.name = a.name;
    f.year = std::atoi(a.year().c_str());
    for (auto& t : a.tracks) {
        if (t.album.id.empty() && t.album.name.empty()) t.album = {a.id, a.name, a.images};
        if (t.album.images.empty()) t.album.images = a.images;
        f.tracks.push_back(std::move(t));
    }
    for (auto& t : f.tracks) trim(t);
    std::erase_if(f.tracks, [](const Track& t) { return t.id.empty(); });
    return f;
}

void fetchNext() {
    auto& s = state();
    if (!s.loaded || s.fetching || s.wanted == 0) return;
    const int64_t now = nowUnix();
    const auto wants = wantedNow();
    // Albums no longer in the library: dropped (their files too).
    std::vector<std::filesystem::path> gone;
    std::erase_if(s.items, [&](const Collection& c) {
        const bool still = std::any_of(wants.begin(), wants.end(), [&](const Want& w) { return w.id == c.id; });
        if (!still) gone.push_back(c.file);
        return !still;
    });
    if (!gone.empty()) {
        saveIndex();
        async(Priority::Low, s.life.ref(), [gone] {
            for (const auto& f : gone) {
                std::error_code ec;
                std::filesystem::remove(f, ec);
            }
        }, [](Result<Unit>) {});
        notify();
    }
    const Want* next = nullptr;
    for (const auto& w : wants)
        if (due(w, now)) {
            next = &w;
            break;
        }
    if (!next) return;
    s.fetching = true;
    s.fetchingId = next->id;
    const Want w = *next;
    const auto dir = listDir();
    s.cts = std::make_shared<YoutubeExplode::CancellationTokenSource>();
    async(
        Priority::Low, s.life.ref(),
        [w, dir, ct = s.cts->token()] {
            Fetched f = fetch(w, ct);
            json a = json::array();
            for (const auto& t : f.tracks) a.push_back(toJson(t));
            const auto file = dir / toWide(fileNameFor(w.id));
            if (!writeFile(file, a.dump(-1, ' ', false, json::error_handler_t::replace))) throw std::runtime_error("cannot write the list");
            return std::make_pair(std::move(f), file);
        },
        [w](Result<std::pair<Fetched, std::filesystem::path>> r) {
            auto& st = state();
            st.fetching = false;
            st.fetchingId.clear();
            st.nextAt = steadyMs() + kGapMs;
            if (!r) {
                st.failedAt[w.id] = nowUnix();
                ST_LOG_WARN("rules", "fetching {} failed: {}", w.id, r.errorMessage());
                return;
            }
            auto& [f, file] = *r;
            Collection c;
            c.id = w.id;
            c.kind = rules::Albums;
            c.name = f.name.empty() ? w.name : f.name;
            c.year = f.year;
            c.file = file;
            c.fetchedAt = nowUnix();
            c.count = static_cast<int>(f.tracks.size());
            if (Collection* old = find(w.id)) *old = std::move(c);
            else st.items.push_back(std::move(c));
            st.failedAt.erase(w.id);
            ST_LOG_INFO("rules", "cached {} ({} tracks)", w.id, f.tracks.size());
            saveIndex();
            notify();
        });
}

void tick() {
    auto& s = state();
    if (s.wanted == 0) return;
    if (!s.loaded) {
        if (!s.loading) load();
        return;
    }
    if (s.fetching || steadyMs() < s.nextAt) return;
    fetchNext();
}

} // namespace

void init() {
    auto& s = state();
    if (s.wired) return;
    s.wired = true;
    ctx().housekeepingHooks.push_back([] { tick(); });
    ctx().persistHooks.push_back([] {   // exit: a fetch in flight stops (App waits for the worker pool)
        if (const auto& cts = state().cts) cts->cancel();
    });
}

void setWanted(uint32_t sources) {
    auto& s = state();
    sources &= rules::Albums;
    if (sources == s.wanted) return;
    const bool more = (sources & ~s.wanted) != 0;
    s.wanted = sources;
    if (more) s.nextAt = 0;
    tick();
}

std::vector<Collection> collections() {
    auto& s = state();
    std::vector<Collection> out;
    for (const auto& c : s.items)
        if (s.wanted & c.kind) out.push_back(c);
    return out;
}

bool busy() { return state().fetching || state().loading; }

std::vector<Track> readTracks(const std::filesystem::path& file) {
    std::vector<Track> out;
    std::ifstream f(file, std::ios::binary);
    if (!f) return out;
    std::ostringstream ss;
    ss << f.rdbuf();
    const json j = json::parse(ss.str(), nullptr, false);
    if (!j.is_array()) return out;
    out.reserve(j.size());
    for (const auto& t : j)
        if (t.is_object()) out.push_back(trackFromJson(t));
    return out;
}

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { state().listeners.emplace_back(std::move(owner), std::move(fn)); }

} // namespace st::app::rulesrc
