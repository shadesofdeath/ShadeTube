// Radio builder: station definitions, stations.json and the batch mix (see StationMix.h).
#include "app/StationMix.h"

#include "app/SmartMix.h"
#include "core/I18n.h"
#include "core/Utf.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <random>
#include <unordered_map>
#include <unordered_set>

namespace st::app::stations {

using catalog::Track;
using json = nlohmann::json;

namespace {

SeedKind kindOf(const std::string& s) {
    if (s == "track") return SeedKind::Track;
    if (s == "tag") return SeedKind::Tag;
    if (s == "mood") return SeedKind::Mood;
    return SeedKind::Artist;
}

std::string artistKey(const Track& t) { return t.artists.empty() ? std::string{} : smartmix::foldName(t.artists.front().name); }

std::string jstr(const json& o, const char* k) {
    const auto it = o.find(k);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

int64_t jnum(const json& o, const char* k, int64_t def = 0) {
    const auto it = o.find(k);
    return it != o.end() && it->is_number() ? it->get<int64_t>() : def;
}

// Each candidate moves a few places at most: rank + a seeded jitter of up to `spread` places.
void lightShuffle(std::vector<Candidate>& v, std::mt19937_64& rng, double spread) {
    std::uniform_real_distribution<double> jitter(0, spread);
    std::vector<std::pair<double, size_t>> keys;
    for (size_t i = 0; i < v.size(); ++i) keys.push_back({static_cast<double>(i) + jitter(rng), i});
    std::stable_sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<Candidate> out;
    out.reserve(v.size());
    for (const auto& k : keys) out.push_back(std::move(v[k.second]));
    v = std::move(out);
}

} // namespace

const char* seedKindName(SeedKind k) {
    switch (k) {
    case SeedKind::Artist: return "artist";
    case SeedKind::Track: return "track";
    case SeedKind::Tag: return "tag";
    case SeedKind::Mood: return "mood";
    }
    return "artist";
}

const std::vector<Mood>& moods() {
    static const std::vector<Mood> list = {
        {"chill", tr(L"Sakin")},          {"happy", tr(L"Neşeli")},       {"energetic", tr(L"Enerjik")},
        {"melancholic", tr(L"Hüzünlü")},  {"romantic", tr(L"Romantik")},  {"dark", tr(L"Karanlık")},
        {"uplifting", tr(L"Coşkulu")},    {"dreamy", tr(L"Rüya gibi")},   {"party", tr(L"Parti")},
    };
    return list;
}

const std::vector<std::string>& genres() {
    static const std::vector<std::string> list = {"pop",  "rock",    "indie",    "electronic", "hip hop", "jazz",
                                                  "soul", "house",   "ambient",  "metal",      "folk",    "classical",
                                                  "r&b",  "techno",  "trip hop", "punk",       "reggae",  "blues"};
    return list;
}

namespace {
std::wstring (*g_tagLabeler)(std::string_view) = nullptr;
}

void setTagLabeler(std::wstring (*labeler)(std::string_view tag)) { g_tagLabeler = labeler; }

std::wstring seedLabel(const Seed& s) {
    if (s.kind == SeedKind::Mood)
        for (const auto& m : moods())
            if (s.name == m.tag) return m.label;
    if (s.kind == SeedKind::Tag) {
        if (g_tagLabeler) return g_tagLabeler(s.name);
        std::wstring w = toWide(s.name);
        if (!w.empty() && w[0] < 0x80) w[0] = static_cast<wchar_t>(std::towupper(w[0]));
        return w;
    }
    return toWide(s.name);
}

std::wstring eraText(const Station& s) {
    if (s.eraFrom > 0 && s.eraTo > 0) return std::to_wstring(s.eraFrom) + L"–" + std::to_wstring(s.eraTo);
    if (s.eraFrom > 0) return std::to_wstring(s.eraFrom) + L"+";
    if (s.eraTo > 0) return L"–" + std::to_wstring(s.eraTo);
    return {};
}

bool isMbid(const std::string& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::wstring defaultName(const Station& s) {
    std::wstring out;
    int shown = 0;
    for (const auto& seed : s.seeds) {
        if (shown == 3) {
            out += L" +" + std::to_wstring(s.seeds.size() - 3);
            break;
        }
        if (!out.empty()) out += L", ";
        out += seedLabel(seed);
        ++shown;
    }
    return out.empty() ? std::wstring(tr(L"Yeni istasyon")) : out;
}

std::wstring displayName(const Station& s) { return s.name.empty() ? defaultName(s) : s.name; }

std::wstring summary(const Station& s) {
    std::wstring out = i18n::format(tr(L"%{} keşif"), {std::to_wstring(static_cast<int>(std::lround(s.discovery * 100)))});
    if (s.hasEra()) out += L" · " + eraText(s);
    return out;
}

std::string definitionKey(const Station& s) {
    std::string k = std::to_string(static_cast<int>(std::lround(s.discovery * 100))) + "|" + std::to_string(s.eraFrom) +
                    "|" + std::to_string(s.eraTo);
    for (const auto& seed : s.seeds) k += "|" + std::string(seedKindName(seed.kind)) + ":" + seed.id + ":" + seed.name + ":" + seed.artist;
    return std::to_string(smartmix::hash(k));
}

double familiarShare(double discovery) { return 0.75 * (1.0 - std::clamp(discovery, 0.0, 1.0)); }

json toJson(const std::vector<Station>& list) {
    json arr = json::array();
    for (const auto& s : list) {
        json seeds = json::array();
        for (const auto& seed : s.seeds) {
            json o{{"kind", seedKindName(seed.kind)}, {"name", seed.name}};
            if (!seed.id.empty()) o["id"] = seed.id;
            if (!seed.artist.empty()) o["artist"] = seed.artist;
            if (!seed.mbid.empty()) o["mbid"] = seed.mbid;
            if (!seed.image.empty()) o["image"] = seed.image;
            seeds.push_back(std::move(o));
        }
        json o{{"id", s.id}, {"name", toUtf8(s.name)}, {"discovery", std::lround(s.discovery * 100) / 100.0},
               {"seeds", std::move(seeds)}, {"created", s.createdAt}};
        if (s.eraFrom > 0) o["eraFrom"] = s.eraFrom;
        if (s.eraTo > 0) o["eraTo"] = s.eraTo;
        if (s.playedAt > 0) o["played"] = s.playedAt;
        arr.push_back(std::move(o));
    }
    return {{"version", 1}, {"stations", std::move(arr)}};
}

std::vector<Station> fromJson(const json& j) {
    std::vector<Station> out;
    if (!j.is_object() || !j.contains("stations") || !j["stations"].is_array()) return out;
    std::unordered_set<std::string> ids;
    for (const auto& o : j["stations"]) {
        if (!o.is_object() || static_cast<int>(out.size()) >= kMaxStations) continue;
        Station s;
        s.id = jstr(o, "id");
        if (s.id.empty() || !ids.insert(s.id).second) continue;
        s.name = toWide(jstr(o, "name"));
        if (const auto it = o.find("seeds"); it != o.end() && it->is_array())
            for (const auto& so : *it) {
                if (!so.is_object() || static_cast<int>(s.seeds.size()) >= kMaxSeeds) continue;
                Seed seed;
                seed.kind = kindOf(jstr(so, "kind"));
                seed.id = jstr(so, "id");
                seed.name = jstr(so, "name");
                seed.artist = jstr(so, "artist");
                seed.mbid = jstr(so, "mbid");
                seed.image = jstr(so, "image");
                if (seed.name.empty()) continue;
                s.seeds.push_back(std::move(seed));
            }
        if (s.seeds.empty()) continue;
        if (const auto it = o.find("discovery"); it != o.end() && it->is_number())
            s.discovery = static_cast<float>(std::clamp(it->get<double>(), 0.0, 1.0));
        auto year = [](int64_t y) { return y <= 0 ? 0 : static_cast<int>(std::clamp<int64_t>(y, kMinYear, kMaxYear)); };
        s.eraFrom = year(jnum(o, "eraFrom"));
        s.eraTo = year(jnum(o, "eraTo"));
        if (s.eraFrom > 0 && s.eraTo > 0 && s.eraFrom > s.eraTo) std::swap(s.eraFrom, s.eraTo);
        s.createdAt = jnum(o, "created");
        s.playedAt = jnum(o, "played");
        out.push_back(std::move(s));
    }
    return out;
}

MixResult mix(const MixInput& in) {
    MixResult res;
    const bool era = in.eraFrom > 0 || in.eraTo > 0;
    auto inEra = [&](int year) { return (in.eraFrom <= 0 || year >= in.eraFrom) && (in.eraTo <= 0 || year <= in.eraTo); };
    std::unordered_set<std::string> ids, keys;
    // Usable once: playable, titled, not blocked / excluded, not a duplicate of a song already taken into a pool.
    auto usable = [&](const Track& t) {
        if (!t.playable || t.name.empty()) return false;
        if (in.blocked && in.blocked(t)) return false;
        if (in.excluded && in.excluded(t)) return false;
        const std::string key = smartmix::trackKey(t);
        if ((!t.id.empty() && ids.contains(t.id)) || (!key.empty() && keys.contains(key))) return false;
        if (!t.id.empty()) ids.insert(t.id);
        if (!key.empty()) keys.insert(key);
        return true;
    };
    // The era: discovery songs by their year; the artists with a song inside it vouch for their unknown-year songs.
    std::unordered_set<std::string> eraArtists;
    std::vector<Candidate> discovery;
    for (const auto& c : in.discovery) {
        if (era && (c.year <= 0 || !inEra(c.year))) continue;
        discovery.push_back(c);
        if (era) eraArtists.insert(artistKey(c.track));
    }
    std::vector<Candidate> familiar;
    for (const auto& c : in.familiar) {
        if (era && c.year > 0 && !inEra(c.year)) continue;
        if (era && c.year <= 0 && !eraArtists.contains(artistKey(c.track))) continue;
        if (usable(c.track)) familiar.push_back(c);
    }
    std::erase_if(discovery, [&](const Candidate& c) { return !usable(c.track); });   // after familiar: it wins
    std::mt19937_64 rng(in.seed ? in.seed : 1);
    lightShuffle(familiar, rng, 6);
    lightShuffle(discovery, rng, 6);

    const double share = familiarShare(in.knob);
    std::unordered_map<std::string, int> perArtist;
    std::string last;
    std::vector<bool> takenF(familiar.size()), takenD(discovery.size());
    // The best candidate of a pool for the next slot: under the artist cap, not the artist just played (second pass:
    // the same artist again, rather than nothing).
    auto pick = [&](const std::vector<Candidate>& pool, std::vector<bool>& taken) -> int {
        for (int pass = 0; pass < 2; ++pass)
            for (size_t i = 0; i < pool.size(); ++i) {
                if (taken[i]) continue;
                const std::string a = artistKey(pool[i].track);
                if (!a.empty() && perArtist[a] >= kMaxPerArtist) continue;
                if (pass == 0 && !a.empty() && a == last) continue;
                return static_cast<int>(i);
            }
        return -1;
    };
    int familiarTaken = 0;
    for (int slot = 0; slot < in.count; ++slot) {
        // Bresenham: after slot n, about share * (n + 1) familiar songs.
        const bool wantFamiliar = familiarTaken < static_cast<int>(std::lround(share * (slot + 1)));
        int fi = -1, di = -1;
        if (wantFamiliar) {
            fi = pick(familiar, takenF);
            if (fi < 0) di = pick(discovery, takenD);
        } else {
            di = pick(discovery, takenD);
            if (di < 0) fi = pick(familiar, takenF);
        }
        if (fi < 0 && di < 0) break;
        const Candidate& c = fi >= 0 ? familiar[static_cast<size_t>(fi)] : discovery[static_cast<size_t>(di)];
        if (fi >= 0) {
            takenF[static_cast<size_t>(fi)] = true;
            ++familiarTaken;
            ++res.familiarCount;
        } else {
            takenD[static_cast<size_t>(di)] = true;
            ++res.discoveryCount;
        }
        last = artistKey(c.track);
        if (!last.empty()) ++perArtist[last];
        res.tracks.push_back(c.track);
        res.fromDiscovery.push_back(fi < 0);
    }
    return res;
}

} // namespace st::app::stations
