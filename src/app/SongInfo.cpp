// "Şarkı hakkında": the chain and the cache (see SongInfo.h).
#include "app/SongInfo.h"

#include "core/Log.h"
#include "core/Paths.h"

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>

namespace st::app::songinfo {

using lyrics::Relation;
using lyrics::RelatedSong;
using lyrics::SongFacts;
using json = nlohmann::json;
namespace fs = std::filesystem;
using OperationCanceled = YoutubeExplode::Exceptions::OperationCanceledException;

namespace {

int64_t nowUnix() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::mutex g_mutex;
fs::path g_dir;   // empty = paths::cacheDir() / "songinfo"
struct Entry {
    SongFacts facts;
    uint64_t used = 0;
};
std::map<std::string, Entry> g_memory;
uint64_t g_clock = 0;

fs::path cacheFile(const std::string& key) {
    if (key.empty()) return {};
    // Ids are plain; a "title|artist" key becomes a hash so any script stays a valid file name.
    std::string safe;
    bool plain = key.size() <= 80;
    for (char c : key)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == ':'))
            plain = false;
    if (plain) {
        for (char c : key) safe.push_back(c == ':' ? '_' : c);
    } else {
        uint64_t h = 1469598103934665603ull;   // FNV-1a
        for (unsigned char c : key) h = (h ^ c) * 1099511628211ull;
        char buf[24];
        std::snprintf(buf, sizeof buf, "n%016llx", static_cast<unsigned long long>(h));
        safe = buf;
    }
    fs::path dir;
    {
        std::lock_guard lock(g_mutex);
        dir = g_dir.empty() ? paths::cacheDir() / L"songinfo" : g_dir;
    }
    return dir / (safe + ".json");
}

void remember(const std::string& key, const SongFacts& f) {
    std::lock_guard lock(g_mutex);
    g_memory[key] = {f, ++g_clock};
    while (g_memory.size() > kMemoryEntries) {
        auto oldest = std::min_element(g_memory.begin(), g_memory.end(),
                                       [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        g_memory.erase(oldest);
    }
}

void writeFile(const fs::path& p, const std::string& text) {
    if (p.empty()) return;
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    auto tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f) return;
    }
    fs::rename(tmp, p, ec);
    if (ec) fs::remove(tmp, ec);
}

bool isMbid(const std::string& id) {
    if (id.size() != 36) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

void addMb(SongFacts& f, Relation kind, const std::vector<mb::detail::RelatedRecording>& list) {
    if (list.empty()) return;
    lyrics::RelationGroup g{kind, {}};
    for (const auto& r : list) {
        if (g.songs.size() >= lyrics::kMaxPerRelation) break;
        RelatedSong s;
        s.title = r.title;
        s.artist = r.artist;
        s.mainArtist = r.mainArtist.empty() ? r.artist : r.mainArtist;
        s.url = "https://musicbrainz.org/recording/" + r.id;
        if (!s.title.empty() && !s.mainArtist.empty()) g.songs.push_back(std::move(s));
    }
    if (!g.songs.empty()) f.relations.push_back(std::move(g));
}

} // namespace

SongFacts fromMusicBrainz(const mb::SongRelations& r) {
    SongFacts f;
    f.source = "musicbrainz";
    addMb(f, Relation::Samples, r.samples);
    addMb(f, Relation::SampledIn, r.sampledIn);
    addMb(f, Relation::CoverOf, r.coverOf);
    addMb(f, Relation::CoveredBy, r.coveredBy);
    addMb(f, Relation::RemixOf, r.remixOf);
    addMb(f, Relation::RemixedBy, r.remixedBy);
    return f;
}

std::string toJson(const SongFacts& f, int64_t now) {
    json rel = json::object();
    for (const auto& g : f.relations) {
        json list = json::array();
        for (const auto& s : g.songs) list.push_back(json::array({s.title, s.artist, s.mainArtist, s.imageUrl, s.year, s.url}));
        rel[lyrics::relationName(g.relation)] = std::move(list);
    }
    return json{{"v", 1},          {"at", now},          {"source", f.source},           {"title", f.title},
                {"artist", f.artist}, {"url", f.url}, {"description", f.description}, {"relations", std::move(rel)}}
        .dump();
}

std::optional<SongFacts> fromJson(const std::string& text, int64_t now) {
    const json j = json::parse(text, nullptr, false);
    if (!j.is_object() || j.value("v", 0) != 1) return std::nullopt;
    const int64_t at = j.contains("at") && j["at"].is_number_integer() ? j["at"].get<int64_t>() : 0;
    auto s = [&](const char* k) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string(); };
    SongFacts f;
    f.source = s("source");
    f.title = s("title");
    f.artist = s("artist");
    f.url = s("url");
    f.description = s("description");
    if (auto it = j.find("relations"); it != j.end() && it->is_object())
        for (const auto& [name, list] : it->items()) {
            Relation kind;
            if (!lyrics::relationFromName(name, kind) || !list.is_array()) continue;
            lyrics::RelationGroup g{kind, {}};
            for (const auto& e : list) {
                if (!e.is_array() || e.size() != 6 || !e[0].is_string() || !e[1].is_string() || !e[2].is_string() ||
                    !e[3].is_string() || !e[4].is_number_integer() || !e[5].is_string())
                    continue;
                RelatedSong r{e[0].get<std::string>(), e[1].get<std::string>(), e[2].get<std::string>(),
                              e[3].get<std::string>(), e[4].get<int>(), e[5].get<std::string>()};
                if (!r.title.empty() && !r.mainArtist.empty() && g.songs.size() < lyrics::kMaxPerRelation) g.songs.push_back(std::move(r));
            }
            if (!g.songs.empty()) f.relations.push_back(std::move(g));
        }
    std::sort(f.relations.begin(), f.relations.end(), [](const auto& a, const auto& b) {
        return static_cast<int>(a.relation) < static_cast<int>(b.relation);
    });
    if (now - at > (f.empty() ? kNoneTtlSec : kFoundTtlSec)) return std::nullopt;   // expired
    return f;
}

std::optional<SongFacts> cached(const std::string& key) {
    if (key.empty()) return std::nullopt;
    {
        std::lock_guard lock(g_mutex);
        if (auto it = g_memory.find(key); it != g_memory.end()) {
            it->second.used = ++g_clock;
            return it->second.facts;
        }
    }
    std::ifstream file(cacheFile(key), std::ios::binary);
    if (!file) return std::nullopt;
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    auto f = fromJson(text, nowUnix());
    if (f) remember(key, *f);
    return f;
}

std::optional<SongFacts> fetch(const Request& r, const CT& ct) {
    if (auto f = cached(r.cacheKey)) return f;
    auto ask = [&](const Provider& p, const char* name) -> std::optional<SongFacts> {
        if (!p) return std::nullopt;
        try {
            return p(ct);
        } catch (const OperationCanceled&) {
            throw;
        } catch (const std::exception& e) {
            if (ct.isCancellationRequested()) throw;
            ST_LOG_WARN("songinfo", "{} failed for {}: {}", name, r.cacheKey, e.what());
            return std::nullopt;
        }
    };
    bool failed = false;
    std::optional<SongFacts> best = ask(r.genius, "genius");
    if (r.genius && !best) failed = true;
    // MusicBrainz when Genius named no related song: its relations join Genius' description.
    if (r.musicbrainz && (!best || best->relations.empty())) {
        if (auto m = ask(r.musicbrainz, "musicbrainz")) {
            if (!best) {
                best = std::move(m);
            } else if (!m->relations.empty()) {
                best->relations = std::move(m->relations);
                best->source = best->description.empty() ? std::string("musicbrainz") : best->source + ",musicbrainz";
            }
        } else {
            failed = true;
        }
    }
    if (!best) return std::nullopt;
    if (!best->empty() || !failed) {
        remember(r.cacheKey, *best);
        writeFile(cacheFile(r.cacheKey), toJson(*best, nowUnix()));
    }
    return best;
}

std::string keyOf(const catalog::Track& t) {
    if (t.name.empty()) return {};
    if (!t.id.empty() && t.id.size() <= 80 && t.id.find_first_of("\\/") == std::string::npos) return t.id;
    return t.name + "|" + (t.artists.empty() ? std::string() : t.artists[0].name);
}

Request requestFor(const catalog::Track& t) {
    Request r;
    r.cacheKey = keyOf(t);
    std::vector<std::string> artists;
    for (const auto& a : t.artists)
        if (!a.name.empty()) artists.push_back(a.name);
    if (t.name.empty()) return r;
    // A title alone finds somebody else's song: Genius and MusicBrainz' name search need an artist.
    if (!artists.empty())
        r.genius = [title = t.name, artists](const CT& ct) { return lyrics::geniusSongFacts(title, artists, ct); };
    if (!artists.empty() || isMbid(t.id)) {
        r.musicbrainz = [id = t.id, title = t.name, artist = artists.empty() ? std::string() : artists[0],
                         durationMs = t.durationMs](const CT& ct) -> std::optional<SongFacts> {
            const mb::SongRelations rel =
                isMbid(id) ? mb::recordingRelations(id, ct) : mb::songRelations(title, artist, durationMs, ct);
            return fromMusicBrainz(rel);
        };
    }
    return r;
}

void setCacheDir(fs::path dir) {
    std::lock_guard lock(g_mutex);
    g_dir = std::move(dir);
}

void clearMemory() {
    std::lock_guard lock(g_mutex);
    g_memory.clear();
}

} // namespace st::app::songinfo
