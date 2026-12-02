// Genres (see Genres.h).
#include "app/Genres.h"

#include "core/Utf.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <map>
#include <unordered_set>

namespace st::app::genres {

namespace {

using json = nlohmann::json;

// ID3v1 0..79 and Winamp's extension 80..191 (133 under its modern name).
constexpr const char* kId3v1[] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge", "Hip-Hop", "Jazz", "Metal", "New Age", "Oldies",
    "Other", "Pop", "R&B", "Rap", "Reggae", "Rock", "Techno", "Industrial", "Alternative", "Ska", "Death Metal", "Pranks",
    "Soundtrack", "Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion", "Trance", "Classical",
    "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise", "Alternative Rock", "Bass", "Soul", "Punk",
    "Space", "Meditative", "Instrumental Pop", "Instrumental Rock", "Ethnic", "Gothic", "Darkwave", "Techno-Industrial",
    "Electronic", "Pop-Folk", "Eurodance", "Dream", "Southern Rock", "Comedy", "Cult", "Gangsta", "Top 40",
    "Christian Rap", "Pop/Funk", "Jungle", "Native American", "Cabaret", "New Wave", "Psychedelic", "Rave", "Showtunes",
    "Trailer", "Lo-Fi", "Tribal", "Acid Punk", "Acid Jazz", "Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock",
    "Folk", "Folk-Rock", "National Folk", "Swing", "Fast Fusion", "Bebop", "Latin", "Revival", "Celtic", "Bluegrass",
    "Avantgarde", "Gothic Rock", "Progressive Rock", "Psychedelic Rock", "Symphonic Rock", "Slow Rock", "Big Band",
    "Chorus", "Easy Listening", "Acoustic", "Humour", "Speech", "Chanson", "Opera", "Chamber Music", "Sonata", "Symphony",
    "Booty Bass", "Primus", "Porn Groove", "Satire", "Slow Jam", "Club", "Tango", "Samba", "Folklore", "Ballad",
    "Power Ballad", "Rhythmic Soul", "Freestyle", "Duet", "Punk Rock", "Drum Solo", "A Cappella", "Euro-House",
    "Dance Hall", "Goa", "Drum & Bass", "Club-House", "Hardcore Techno", "Terror", "Indie", "BritPop", "Afro-Punk",
    "Polsk Punk", "Beat", "Christian Gangsta Rap", "Heavy Metal", "Black Metal", "Crossover", "Contemporary Christian",
    "Christian Rock", "Merengue", "Salsa", "Thrash Metal", "Anime", "J-Pop", "Synthpop", "Abstract", "Art Rock",
    "Baroque", "Bhangra", "Big Beat", "Breakbeat", "Chillout", "Downtempo", "Dub", "EBM", "Eclectic", "Electro",
    "Electroclash", "Emo", "Experimental", "Garage", "Global", "IDM", "Illbient", "Industro-Goth", "Jam Band",
    "Krautrock", "Leftfield", "Lounge", "Math Rock", "New Romantic", "Nu-Breakz", "Post-Punk", "Post-Rock", "Psytrance",
    "Shoegaze", "Space Rock", "Trop Rock", "World Music", "Neoclassical", "Audiobook", "Audio Theatre",
    "Neue Deutsche Welle", "Podcast", "Indie Rock", "G-Funk", "Dubstep", "Garage Rock", "Psybient"};
static_assert(sizeof(kId3v1) / sizeof(kId3v1[0]) == 192);

std::string_view trimPunct(std::string_view s) {
    const auto junk = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '&' || c == '+' || c == '-' || c == '.' || c == '"' ||
               c == '\'';
    };
    while (!s.empty() && junk(s.front())) s.remove_prefix(1);
    while (!s.empty() && junk(s.back())) s.remove_suffix(1);
    return s;
}

bool allDigits(std::string_view s) { return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); }

// One part of a tag value: "(17)", "17", "(17)Rock", "(RX)", "Rock".
std::string partName(std::string_view p) {
    p = trimPunct(p);
    while (!p.empty() && p.front() == '(') {   // leading "(code)" groups
        const size_t close = p.find(')');
        if (close == std::string_view::npos) break;
        const std::string_view inner = p.substr(1, close - 1);
        std::string_view rest = trimPunct(p.substr(close + 1));
        if (rest.empty()) {
            if (allDigits(inner)) {
                const int code = std::atoi(std::string(inner).c_str());
                return id3v1(code) ? std::string(id3v1(code)) : std::string{};
            }
            return {};   // "(RX)", "(CR)" alone
        }
        p = rest;   // "(17)Rock": the text wins
    }
    if (allDigits(p)) {
        const int code = std::atoi(std::string(p).c_str());
        return id3v1(code) ? std::string(id3v1(code)) : std::string{};
    }
    return std::string(p);
}

} // namespace

const char* id3v1(int code) { return code >= 0 && code < 192 ? kId3v1[code] : nullptr; }

std::string key(std::string_view genre) {
    std::wstring w = foldForSearch(toWide(genre));
    std::wstring out;
    out.reserve(w.size());
    bool space = false;
    for (wchar_t c : w) {
        if (c == L'-' || c == L'_' || c == L' ' || c == L'\t' || c == 0x00A0) {
            space = !out.empty();
            continue;
        }
        if (space) out += L' ';
        space = false;
        out += c;
    }
    if (std::all_of(out.begin(), out.end(), [](wchar_t c) { return (c >= L'0' && c <= L'9') || c == L' '; })) return {};
    return toUtf8(out);
}

std::string label(std::string_view genre) {
    std::wstring w = toWide(genre);
    const bool hasUpper = std::any_of(w.begin(), w.end(), [](wchar_t c) { return std::iswupper(c) != 0; });
    if (hasUpper) return std::string(genre);
    if (key(genre) == "r&b") return "R&B";
    bool start = true;
    for (auto& c : w) {
        if (start && std::iswalpha(c)) {
            const std::wstring up = toUpperData(std::wstring(1, c));
            if (up.size() == 1) c = up[0];
        }
        start = c == L' ' || c == L'-' || c == L'/' || c == L'(';
    }
    return toUtf8(w);
}

std::vector<std::string> split(std::string_view value) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    size_t p = 0;
    while (p <= value.size()) {
        size_t q = value.find_first_of(std::string_view(";,/|\\\0", 6), p);
        if (q == std::string_view::npos) q = value.size();
        const std::string name = partName(value.substr(p, q - p));
        if (!name.empty()) {
            const std::string k = key(name);
            if (!k.empty() && seen.insert(k).second) out.push_back(name);
        }
        p = q + 1;
    }
    return out;
}

std::vector<std::string> splitAll(const std::vector<std::string>& values) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto& v : values)
        for (auto& g : split(v))
            if (seen.insert(key(g)).second) out.push_back(std::move(g));
    return out;
}

bool has(const std::vector<std::string>& genres, std::string_view wantedKey) {
    return std::any_of(genres.begin(), genres.end(), [&](const std::string& g) { return key(g) == wantedKey; });
}

std::vector<Count> aggregate(const std::vector<std::vector<std::string>>& perItem, int minItems, size_t max) {
    struct Acc {
        int items = 0;
        std::map<std::string, int> spellings;
        size_t firstSeen = 0;
    };
    std::unordered_map<std::string, Acc> acc;
    size_t order = 0;
    for (const auto& item : perItem) {
        std::unordered_set<std::string> mine;
        for (const auto& g : item) {
            const std::string k = key(g);
            if (k.empty() || !mine.insert(k).second) continue;
            auto [it, fresh] = acc.try_emplace(k);
            if (fresh) it->second.firstSeen = order++;
            ++it->second.items;
            ++it->second.spellings[label(g)];
        }
    }
    std::vector<Count> out;
    for (auto& [k, a] : acc) {
        if (a.items < minItems) continue;
        // The most used spelling; ties: the alphabetically first (stable across runs).
        std::string best;
        int bestN = -1;
        for (const auto& [s, n] : a.spellings)
            if (n > bestN) {
                best = s;
                bestN = n;
            }
        out.push_back({k, best, a.items});
    }
    std::sort(out.begin(), out.end(), [](const Count& x, const Count& y) {
        if (x.items != y.items) return x.items > y.items;
        return x.label < y.label;
    });
    if (out.size() > max) out.resize(max);
    return out;
}

// ---- ArtistGenres ----------------------------------------------------------------------------------------------------

std::string ArtistGenres::nameKey(std::string_view name) {
    const std::string k = key(name);
    return k.empty() ? std::string{} : "n:" + k;
}

std::string ArtistGenres::keyOf(const catalog::ArtistRef& a) { return !a.id.empty() ? a.id : nameKey(a.name); }

void ArtistGenres::set(const catalog::ArtistRef& a, std::vector<std::string> genres, int64_t at, std::string source) {
    const std::string k = keyOf(a);
    if (k.empty()) return;
    ArtistEntry e{std::move(genres), at, std::move(source)};
    auto& slot = map_[k];
    if (slot.genres != e.genres || slot.at == 0) ++revision_;
    slot = e;
    // A name answer also serves the other credits of that name (an id answer does not: two artists may share it).
    if (a.id.empty()) return;
    if (const std::string nk = nameKey(a.name); !nk.empty()) {
        auto it = map_.find(nk);
        if (it == map_.end() || it->second.genres.empty()) map_[nk] = std::move(e);
    }
}

const ArtistEntry* ArtistGenres::find(const catalog::ArtistRef& a) const {
    if (!a.id.empty())
        if (const auto it = map_.find(a.id); it != map_.end()) return &it->second;
    if (const std::string nk = nameKey(a.name); !nk.empty())
        if (const auto it = map_.find(nk); it != map_.end()) return &it->second;
    return nullptr;
}

bool ArtistGenres::fresh(const catalog::ArtistRef& a, int64_t now, int64_t maxAge) const {
    const ArtistEntry* e = find(a);
    return e && now - e->at < maxAge && now >= e->at;
}

bool ArtistGenres::load(const std::filesystem::path& file) {
    map_.clear();
    ++revision_;
    std::ifstream f(file, std::ios::binary);
    if (!f) return false;
    const json j = json::parse(f, nullptr, false);
    if (!j.is_object() || !j.contains("artists") || !j["artists"].is_object()) return false;
    for (const auto& [k, v] : j["artists"].items()) {
        if (!v.is_object()) continue;
        ArtistEntry e;
        if (const auto g = v.find("g"); g != v.end() && g->is_array())
            for (const auto& s : *g)
                if (s.is_string()) e.genres.push_back(s.get<std::string>());
        e.at = v.value("t", int64_t{0});
        e.source = v.value("s", std::string{});
        map_.emplace(k, std::move(e));
    }
    return true;
}

bool ArtistGenres::save(const std::filesystem::path& file) const {
    std::vector<const std::pair<const std::string, ArtistEntry>*> items;
    items.reserve(map_.size());
    for (const auto& kv : map_) items.push_back(&kv);
    std::sort(items.begin(), items.end(), [](auto* a, auto* b) { return a->second.at > b->second.at; });
    if (items.size() > kMaxEntries) items.resize(kMaxEntries);
    json artists = json::object();
    for (const auto* kv : items) artists[kv->first] = {{"g", kv->second.genres}, {"t", kv->second.at}, {"s", kv->second.source}};
    const std::string data = json{{"version", 1}, {"artists", std::move(artists)}}.dump(-1, ' ', false, json::error_handler_t::replace);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    auto tmp = file;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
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

} // namespace st::app::genres
