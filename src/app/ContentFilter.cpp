// İçerik filtreleri (see ContentFilter.h).
#include "app/ContentFilter.h"

#include "app/Blacklist.h"
#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>

namespace st::app::filters {

namespace {

using json = nlohmann::json;
using catalog::ArtistRef;
using catalog::Track;

bool base62(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool isBareId(std::string_view s) { return s.size() == 22 && std::all_of(s.begin(), s.end(), base62); }

SpotifyId toKey(std::string_view id) {
    SpotifyId k{};
    std::memcpy(k.data(), id.data(), std::min<size_t>(id.size(), k.size()));
    return k;
}

std::string_view trim(std::string_view s) {
    const auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && ws(s.front())) s.remove_prefix(1);
    while (!s.empty() && ws(s.back())) s.remove_suffix(1);
    return s;
}

std::string lowerAscii(std::string_view s) {
    std::string out(s);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// One CSV record's fields (RFC 4180 quotes, "" inside quotes); the line has no newline.
std::vector<std::string> csvFields(std::string_view line) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false, wasQuoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cur += '"';
                    ++i;
                } else {
                    quoted = false;
                }
            } else {
                cur += c;
            }
        } else if (c == '"' && trim(cur).empty()) {
            quoted = wasQuoted = true;
            cur.clear();
        } else if (c == ',') {
            out.push_back(wasQuoted ? cur : std::string(trim(cur)));
            cur.clear();
            wasQuoted = false;
        } else {
            cur += c;
        }
    }
    out.push_back(wasQuoted ? cur : std::string(trim(cur)));
    return out;
}

// Collects entries while parsing.
struct Builder {
    std::map<std::string, std::set<std::string>> namesById;   // id -> folded names (for the weak index)
    std::set<std::string> ids;
    std::set<std::string> nameOnly;
    size_t skipped = 0;

    void add(std::string_view rawId, std::string_view name) {
        const std::string id = spotifyArtistId(rawId);
        const std::string folded = foldName(name);
        if (!id.empty()) {
            ids.insert(id);
            if (!folded.empty()) namesById[id].insert(folded);
        } else if (trim(rawId).empty() && !folded.empty()) {
            nameOnly.insert(folded);
        } else {
            ++skipped;   // an id column that holds no Spotify id
        }
    }

    AiList finish() {
        AiList l;
        l.ids.reserve(ids.size());
        for (const auto& id : ids) l.ids.push_back(toKey(id));   // std::set: already sorted (same order as the keys)
        std::sort(l.ids.begin(), l.ids.end());
        // Weak names: a name that two listed profiles share is a common name; short names are words.
        std::map<std::string, int> uses;
        for (const auto& [id, names] : namesById)
            for (const auto& n : names) ++uses[n];
        for (const auto& [n, count] : uses)
            if (count == 1 && toWide(n).size() >= 3) l.weakNames.push_back(n);
        l.nameOnly.assign(nameOnly.begin(), nameOnly.end());
        l.entries = l.ids.size() + l.nameOnly.size();
        return l;
    }
};

// JSON lists: Spicetify's trashbin, loved.music's, or arrays of objects / strings.
bool parseJson(std::string_view text, Builder& b) {
    const json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded()) return false;
    auto fromObject = [&b](const json& o) {
        if (o.is_string()) {
            b.add(o.get<std::string>(), {});
            return;
        }
        if (!o.is_object()) {
            ++b.skipped;
            return;
        }
        auto s = [&o](const char* k) {
            const auto it = o.find(k);
            return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        std::string id = s("id");
        if (id.empty()) id = s("spotify_id");
        if (id.empty()) id = s("artistId");
        if (id.empty()) id = s("uri");
        if (const auto sp = o.find("spotify"); id.empty() && sp != o.end()) {
            if (sp->is_string()) id = sp->get<std::string>();
            else if (sp->is_object()) {
                if (sp->contains("artistId") && (*sp)["artistId"].is_string()) id = (*sp)["artistId"].get<std::string>();
                else if (sp->contains("artistUri") && (*sp)["artistUri"].is_string()) id = (*sp)["artistUri"].get<std::string>();
            }
        }
        std::string name = s("name");
        if (name.empty()) name = s("artist");
        b.add(id, name);
    };
    const json* list = &j;
    if (j.is_object()) {
        const auto it = j.find("artists");
        if (it == j.end()) return false;
        list = &*it;
    }
    if (list->is_object()) {   // trashbin: {"spotify:artist:<id>": true}
        for (const auto& [k, v] : list->items())
            if (!v.is_boolean() || v.get<bool>()) b.add(k, {});
        return true;
    }
    if (!list->is_array()) return false;
    for (const auto& o : *list) fromObject(o);
    return true;
}

void parseLines(std::string_view text, Builder& b) {
    int nameCol = -1, idCol = -1;
    size_t columns = 0;
    bool first = true;
    size_t p = 0;
    while (p <= text.size()) {
        size_t q = text.find('\n', p);
        if (q == std::string_view::npos) q = text.size();
        std::string_view line = trim(text.substr(p, q - p));
        p = q + 1;
        if (line.empty() || line.front() == '#' || line.front() == '!') continue;
        if (first) {
            first = false;
            // A header names the columns (and holds no id itself).
            const auto f = csvFields(line);
            bool header = false;
            for (size_t i = 0; i < f.size(); ++i) {
                const std::string h = lowerAscii(trim(f[i]));
                if (h == "artist" || h == "name" || h == "artist_name" || h == "artistname") nameCol = static_cast<int>(i), header = true;
                else if (h == "id" || h == "spotify_id" || h == "artist_id" || h == "artistid" || h == "spotify" || h == "uri" ||
                         h == "spotify_uri" || h == "url")
                    idCol = static_cast<int>(i), header = true;
            }
            if (header && spotifyArtistId(line).empty()) {
                columns = f.size();
                continue;
            }
            nameCol = idCol = -1;
        }
        if (idCol < 0 && nameCol < 0) {   // no header: a link / URI / id per line
            const std::string id = spotifyArtistId(line);
            if (!id.empty()) b.add(id, {});
            else ++b.skipped;
            continue;
        }
        auto f = csvFields(line);
        // An unquoted name with commas in it: the id is the last field, the name everything before it (the usual
        // "artist,id" layout).
        if (f.size() > columns && columns == 2 && idCol == 1 && nameCol == 0 && line.front() != '"')
            if (const size_t comma = line.rfind(','); comma != std::string_view::npos)
                f = {std::string(trim(line.substr(0, comma))), std::string(trim(line.substr(comma + 1)))};
        const std::string id = idCol >= 0 && idCol < static_cast<int>(f.size()) ? f[idCol] : std::string{};
        const std::string name = nameCol >= 0 && nameCol < static_cast<int>(f.size()) ? f[nameCol] : std::string{};
        if (id.empty() && name.empty()) {
            ++b.skipped;
            continue;
        }
        b.add(id, name);
    }
}

// ---- state -------------------------------------------------------------------------------------------------------

struct State {
    std::shared_ptr<const AiList> list;
    std::vector<Correction> corrections;
    std::filesystem::path file;
    bool loaded = false;
    Policy policy;
    uint64_t revision = 1;
    std::vector<std::function<void()>> listeners;
};

State& state() {
    static State s;
    return s;
}

int64_t nowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// "spotify", "mb" (a bare MBID), the prefix of other ids ("ytm", "local"...), "" for no id (the kara liste's rule).
std::string catalogOf(const std::string& id) {
    if (id.empty()) return {};
    if (id.rfind("spotify:", 0) == 0) return "spotify";
    const size_t colon = id.find(':');
    return colon == std::string::npos ? std::string("mb") : id.substr(0, colon);
}

bool correctionMatches(const Correction& c, const ArtistRef& a) {
    if (!a.id.empty() && c.id == a.id) return true;
    if (a.name.empty() || c.name.empty() || foldName(c.name) != foldName(a.name)) return false;
    return a.id.empty() || c.id.empty() || catalogOf(c.id) != catalogOf(a.id);
}

std::filesystem::path storeFile() {
    auto& s = state();
    if (s.file.empty()) s.file = paths::appData() / L"content-filters.json";
    return s.file;
}

bool writeAtomic(const std::filesystem::path& file, std::string_view data) {
    auto tmp = file;
    tmp += L".tmp";
    std::error_code ec;
    {
        std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
        if (f.fail()) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

void readStore() {
    auto& s = state();
    s.corrections.clear();
    s.loaded = true;
    std::ifstream f(storeFile(), std::ios::binary);
    if (!f) return;
    const json j = json::parse(f, nullptr, false);
    f.close();
    bool damaged = !j.is_object();
    if (!damaged) {
        const auto it = j.find("artists");
        if (it != j.end() && it->is_array()) {
            for (const auto& o : *it) {
                if (!o.is_object()) {
                    damaged = true;
                    continue;
                }
                Correction c;
                c.id = o.value("id", std::string{});
                c.name = o.value("n", std::string{});
                c.ai = o.value("ai", false);
                c.at = o.value("t", int64_t{0});
                if (c.id.empty() && c.name.empty()) continue;
                s.corrections.push_back(std::move(c));
            }
        } else if (it != j.end()) {
            damaged = true;
        }
    }
    if (damaged) {
        std::error_code ec;
        auto bad = storeFile();
        bad += L".bad";
        std::filesystem::copy_file(storeFile(), bad, std::filesystem::copy_options::overwrite_existing, ec);
        ST_LOG_WARN("filters", "content-filters.json is damaged: kept as content-filters.json.bad");
    }
}

void ensureLoaded() {
    if (!state().loaded) readStore();
}

void saveStore() {
    json artists = json::array();
    for (const auto& c : state().corrections) artists.push_back({{"id", c.id}, {"n", c.name}, {"ai", c.ai}, {"t", c.at}});
    const json j = {{"version", 1}, {"artists", std::move(artists)}};
    if (!writeAtomic(storeFile(), j.dump(-1, ' ', false, json::error_handler_t::replace)))
        ST_LOG_ERROR("filters", "failed to write content-filters.json");
}

void changed() {
    ++state().revision;
    auto ls = state().listeners;   // a listener may register another one
    for (auto& fn : ls)
        if (fn) fn();
}

} // namespace

// ---- the list ------------------------------------------------------------------------------------------------------

const std::vector<AiListSource>& aiListSources() {
    static const std::vector<AiListSource> s = {
        {"CennoxX/spotify-ai-blocker", "https://raw.githubusercontent.com/CennoxX/spotify-ai-blocker/main/SpotifyAiArtists.csv", "MIT"},
        {"loved.music", "https://raw.githubusercontent.com/gounetmusic/loved-music-ai-artists/main/ai-artists.csv", "CC BY 4.0"},
    };
    return s;
}

bool AiList::hasId(std::string_view id) const {
    if (!isBareId(id)) return false;
    return std::binary_search(ids.begin(), ids.end(), toKey(id));
}

bool AiList::hasWeakName(const std::string& folded) const { return std::binary_search(weakNames.begin(), weakNames.end(), folded); }

bool AiList::hasNameOnly(const std::string& folded) const { return std::binary_search(nameOnly.begin(), nameOnly.end(), folded); }

size_t AiList::memoryBytes() const {
    size_t n = ids.capacity() * sizeof(SpotifyId) + (weakNames.capacity() + nameOnly.capacity()) * sizeof(std::string);
    for (const auto* v : {&weakNames, &nameOnly})
        for (const auto& s : *v)
            if (s.capacity() > 15) n += s.capacity() + 1;
    return n;
}

std::string spotifyArtistId(std::string_view s) {
    s = trim(s);
    if (isBareId(s)) return std::string(s);
    for (const std::string_view prefix : {std::string_view("spotify:artist:"), std::string_view("/artist/")}) {
        const size_t at = s.find(prefix);
        if (at == std::string_view::npos) continue;
        std::string_view rest = s.substr(at + prefix.size());
        size_t n = 0;
        while (n < rest.size() && base62(rest[n])) ++n;
        if (n == 22) return std::string(rest.substr(0, 22));
    }
    return {};
}

std::string foldName(std::string_view name) {
    const std::wstring w = foldForSearch(toWide(name));
    std::wstring out;
    out.reserve(w.size());
    bool space = false;
    for (wchar_t c : w) {
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x00A0) {
            space = !out.empty();
            continue;
        }
        if (space) out += L' ';
        space = false;
        out += c;
    }
    return toUtf8(out);
}

AiList parseAiList(std::string_view text, size_t* skipped) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF)
        text.remove_prefix(3);
    Builder b;
    const std::string_view t = trim(text);
    if (!t.empty() && (t.front() == '{' || t.front() == '[')) {
        if (!parseJson(t, b)) ++b.skipped;
    } else {
        parseLines(text, b);
    }
    if (skipped) *skipped = b.skipped;
    return b.finish();
}

bool refreshDue(const AiListMeta& m, int64_t now) {
    if (m.checkedAt > 0 && now - m.checkedAt < kRetryAfter && now >= m.checkedAt) return false;
    return m.fetchedAt <= 0 || now - m.fetchedAt >= kRefreshEvery || now < m.fetchedAt;
}

bool acceptable(const AiList& fresh, size_t entriesInUse) {
    return fresh.entries >= kMinEntries && fresh.entries * 2 >= entriesInUse;
}

bool saveAiListText(const std::filesystem::path& dir, std::string_view text) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return writeAtomic(dir / L"ai-artists.txt", text);
}

std::optional<std::string> loadAiListText(const std::filesystem::path& dir) {
    std::ifstream f(dir / L"ai-artists.txt", std::ios::binary);
    if (!f) return std::nullopt;
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool saveAiListMeta(const std::filesystem::path& dir, const AiListMeta& m) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const json j = {{"version", 1},       {"fetchedAt", m.fetchedAt}, {"checkedAt", m.checkedAt}, {"source", m.source},
                    {"etag", m.etag},     {"entries", m.entries},     {"error", m.error}};
    return writeAtomic(dir / L"ai-artists.json", j.dump(-1, ' ', false, json::error_handler_t::replace));
}

AiListMeta loadAiListMeta(const std::filesystem::path& dir) {
    AiListMeta m;
    std::ifstream f(dir / L"ai-artists.json", std::ios::binary);
    if (!f) return m;
    const json j = json::parse(f, nullptr, false);
    if (!j.is_object()) return m;
    auto num = [&j](const char* k) {
        const auto it = j.find(k);
        return it != j.end() && it->is_number() ? it->get<int64_t>() : int64_t{0};
    };
    auto str = [&j](const char* k) {
        const auto it = j.find(k);
        return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    m.fetchedAt = num("fetchedAt");
    m.checkedAt = num("checkedAt");
    m.entries = static_cast<size_t>(std::max<int64_t>(0, num("entries")));
    m.source = str("source");
    m.etag = str("etag");
    m.error = str("error");
    return m;
}

FetchResult fetchAiList(const AiListMeta& current, size_t entriesInUse, int64_t now, const Getter& getter) {
    Getter get = getter;
    if (!get)
        get = [](const std::string& url, const std::string& ifNoneMatch) {
            HttpAnswer a;
            http::Headers headers{{"Accept", "text/csv, text/plain, */*"}};
            if (!ifNoneMatch.empty()) headers.emplace_back("If-None-Match", ifNoneMatch);
            try {
                const auto r = http::get(url, std::move(headers));
                a.status = r.statusCode;
                a.etag = r.header("ETag").value_or("");
                if (r.isSuccessStatusCode()) a.body = r.body;
            } catch (const std::exception& e) {
                a.error = e.what();
            }
            return a;
        };
    FetchResult r;
    r.meta = current;
    r.meta.checkedAt = now;
    std::string lastError;
    for (const auto& s : aiListSources()) {
        const bool inUse = entriesInUse > 0 && current.source == s.name;
        const HttpAnswer a = get(s.url, inUse ? current.etag : std::string{});
        if (a.status == 304 && inUse) {
            r.kind = FetchResult::Kind::Unchanged;
            r.meta.fetchedAt = now;
            r.meta.error.clear();
            ST_LOG_INFO("filters", "AI list unchanged ({})", s.name);
            return r;
        }
        if (a.status >= 200 && a.status < 300) {
            size_t skipped = 0;
            auto list = std::make_shared<AiList>(parseAiList(a.body, &skipped));
            if (acceptable(*list, entriesInUse)) {
                r.kind = FetchResult::Kind::Updated;
                r.meta.fetchedAt = now;
                r.meta.source = s.name;
                r.meta.etag = a.etag;
                r.meta.entries = list->entries;
                r.meta.error.clear();
                r.text = a.body;
                r.list = std::move(list);
                ST_LOG_INFO("filters", "AI list from {}: {} entries ({} rows skipped)", s.name, r.meta.entries, skipped);
                return r;
            }
            lastError = std::format("{}: {} entries", s.name, list->entries);
        } else {
            lastError = a.status ? std::format("{}: HTTP {}", s.name, a.status) : std::format("{}: {}", s.name, a.error);
        }
        ST_LOG_WARN("filters", "AI list source failed: {}", lastError);
    }
    r.meta.error = lastError.empty() ? std::string("no source") : lastError;
    return r;
}

// ---- matching ------------------------------------------------------------------------------------------------------

void setAiList(std::shared_ptr<const AiList> list) {
    state().list = std::move(list);
    changed();
}

std::shared_ptr<const AiList> aiList() { return state().list; }

AiVerdict aiVerdict(const ArtistRef& a) {
    ensureLoaded();
    const auto& s = state();
    if (a.id.empty() && a.name.empty()) return AiVerdict::No;
    // The user's correction: an exact id first, then the newest one matching by name.
    const Correction* hit = nullptr;
    for (const auto& c : s.corrections)
        if (!a.id.empty() && c.id == a.id) {
            hit = &c;
            break;
        }
    if (!hit)
        for (const auto& c : s.corrections)
            if (correctionMatches(c, a)) {
                hit = &c;
                break;
            }
    if (hit) return hit->ai ? AiVerdict::MarkedAi : AiVerdict::MarkedNotAi;
    return listVerdict(a);
}

AiVerdict listVerdict(const ArtistRef& a) {
    const AiList* l = state().list.get();
    if (!l || l->entries == 0) return AiVerdict::No;
    const bool spotify = a.id.rfind("spotify:artist:", 0) == 0;
    if (spotify && l->hasId(std::string_view(a.id).substr(15))) return AiVerdict::Listed;
    if (a.name.empty() || (l->nameOnly.empty() && (spotify || l->weakNames.empty()))) return AiVerdict::No;
    const std::string folded = foldName(a.name);
    if (l->hasNameOnly(folded)) return AiVerdict::Listed;
    if (!spotify && l->hasWeakName(folded)) return AiVerdict::Name;
    return AiVerdict::No;
}

bool isAiArtist(const ArtistRef& a) { return certain(aiVerdict(a)); }

bool isAiCredit(const std::vector<ArtistRef>& credits) {
    return std::any_of(credits.begin(), credits.end(), [](const ArtistRef& a) { return isAiArtist(a); });
}

bool isAiTrack(const Track& t) { return isAiCredit(t.artists); }

bool likelyAiTrack(const Track& t) {
    return std::any_of(t.artists.begin(), t.artists.end(), [](const ArtistRef& a) {
        const AiVerdict v = aiVerdict(a);
        return certain(v) || v == AiVerdict::Name;
    });
}

// ---- corrections ---------------------------------------------------------------------------------------------------

void setCorrection(const ArtistRef& a, std::optional<bool> ai) {
    ensureLoaded();
    if (a.id.empty() && a.name.empty()) return;
    auto& s = state();
    const size_t before = s.corrections.size();
    std::erase_if(s.corrections, [&](const Correction& c) { return correctionMatches(c, a); });
    if (ai) s.corrections.insert(s.corrections.begin(), Correction{a.id, a.name, *ai, nowSeconds()});
    if (!ai && s.corrections.size() == before) return;
    ST_LOG_INFO("filters", "AI correction for {}: {}", a.name, ai ? (*ai ? "AI" : "not AI") : "cleared");
    saveStore();
    changed();
}

const std::vector<Correction>& corrections() {
    ensureLoaded();
    return state().corrections;
}

void setStoreFile(const std::filesystem::path& file) {
    state().file = file;
    readStore();
    changed();
}

// ---- policy --------------------------------------------------------------------------------------------------------

AiMode aiModeFrom(std::string_view setting) {
    if (setting == "mark") return AiMode::Mark;
    if (setting == "hide") return AiMode::Hide;
    return AiMode::Off;
}

const char* aiModeName(AiMode m) {
    switch (m) {
    case AiMode::Mark: return "mark";
    case AiMode::Hide: return "hide";
    default: return "off";
    }
}

void setPolicy(const Policy& p) {
    if (state().policy == p) return;
    state().policy = p;
    changed();
}

const Policy& policy() { return state().policy; }

bool explicitSkipped(const Track& t) { return state().policy.skipExplicit && t.explicitContent; }

bool keepOutOfPicks(const Track& t) {
    if (blacklist::isBlocked(t) || explicitSkipped(t)) return true;
    return state().policy.ai != AiMode::Off && likelyAiTrack(t);
}

bool skipsInPlayback(const Track& t) { return blacklist::isBlocked(t) || explicitSkipped(t); }

bool markAi(const Track& t) { return state().policy.ai != AiMode::Off && isAiTrack(t); }

bool markAi(const ArtistRef& a) { return state().policy.ai != AiMode::Off && isAiArtist(a); }

bool hideAi(const Track& t) { return state().policy.ai == AiMode::Hide && isAiTrack(t); }

bool hideAi(const ArtistRef& a) { return state().policy.ai == AiMode::Hide && isAiArtist(a); }

bool hideAi(const std::vector<ArtistRef>& credits) { return state().policy.ai == AiMode::Hide && isAiCredit(credits); }

size_t dropHidden(std::vector<Track>& tracks) {
    if (state().policy.ai != AiMode::Hide) return 0;
    const size_t before = tracks.size();
    std::erase_if(tracks, [](const Track& t) { return isAiTrack(t); });
    return before - tracks.size();
}

void dropHidden(catalog::SearchResults& r) {
    if (state().policy.ai != AiMode::Hide) return;
    std::unordered_set<std::string> gone;
    auto note = [&gone](const std::string& id) {
        gone.insert(id);
        return true;
    };
    std::erase_if(r.tracks, [&](const Track& t) { return isAiTrack(t) && note(t.id); });
    std::erase_if(r.albums, [&](const catalog::Album& a) { return isAiCredit(a.artists) && note(a.id); });
    std::erase_if(r.artists, [&](const catalog::Artist& a) { return isAiArtist({a.id, a.name}) && note(a.id); });
    if (gone.contains(r.topResult)) r.topResult.clear();
}

bool likelyAiArtist(const ArtistRef& a) {
    const AiVerdict v = aiVerdict(a);
    return certain(v) || v == AiVerdict::Name;
}

bool keepOutOfPicks(const catalog::Album& a) {
    return state().policy.ai != AiMode::Off && std::any_of(a.artists.begin(), a.artists.end(), likelyAiArtist);
}

bool keepOutOfPicks(const catalog::Artist& a) { return state().policy.ai != AiMode::Off && likelyAiArtist({a.id, a.name}); }

bool keepOutOfPicks(const catalog::CardItem& it) {
    using K = catalog::CardItem::Kind;
    if (it.kind == K::Track) return keepOutOfPicks(it.track);
    if (state().policy.ai == AiMode::Off) return false;
    if (it.kind == K::Artist) return likelyAiArtist({it.id, it.title});
    return std::any_of(it.artists.begin(), it.artists.end(), likelyAiArtist);
}

uint64_t revision() { return state().revision * 1'000'003ull + blacklist::revision(); }

void onChanged(std::function<void()> fn) {
    if (fn) state().listeners.push_back(std::move(fn));
}

} // namespace st::app::filters
