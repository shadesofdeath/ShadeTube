// Sanatçı dünya haritası, the pure part (see WorldMap.h).
#include "app/WorldMap.h"

#include "core/I18n.h"
#include "core/Resources.h"
#include "core/SafeFile.h"
#include "core/Utf.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

namespace st::app::worldmap {

using json = nlohmann::json;

// ---- Projection -----------------------------------------------------------------------------------------------------

MapPoint project(double lonDeg, double latDeg) {
    constexpr double kPi = 3.14159265358979323846;
    constexpr double A1 = 1.340264, A2 = -0.081106, A3 = 0.000893, A4 = 0.003796;
    const double m = std::sqrt(3.0) / 2.0;
    const double lambda = std::clamp(lonDeg, -180.0, 180.0) * kPi / 180.0;
    const double phi = std::clamp(latDeg, -90.0, 90.0) * kPi / 180.0;
    const double theta = std::asin(m * std::sin(phi));
    const double t2 = theta * theta, t6 = t2 * t2 * t2;
    const double x = lambda * std::cos(theta) / (m * (A1 + 3 * A2 * t2 + t6 * (7 * A3 + 9 * A4 * t2)));
    const double y = theta * (A1 + A2 * t2 + t6 * (A3 + A4 * t2));
    return {static_cast<float>(x), static_cast<float>(-y)};
}

// ---- The map ----------------------------------------------------------------------------------------------------------

bool Country::contains(MapPoint p) const {
    if (rings.empty() || p.x < min.x || p.x > max.x || p.y < min.y || p.y > max.y) return false;
    bool inside = false;
    for (const auto& ring : rings) {
        const size_t n = ring.size();
        for (size_t i = 0, j = n - 1; i < n; j = i++) {
            const MapPoint a = ring[i], b = ring[j];
            if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) inside = !inside;
        }
    }
    return inside;
}

namespace {

// world.bin's varints (see tools/worldmap.py).
struct Reader {
    std::string_view s;
    size_t at = 0;
    bool ok = true;
    uint64_t uv() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (at >= s.size()) {
                ok = false;
                return 0;
            }
            const auto b = static_cast<uint8_t>(s[at++]);
            v |= static_cast<uint64_t>(b & 0x7F) << shift;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    int64_t sv() {
        const uint64_t v = uv();
        return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1);
    }
    std::string_view bytes(size_t n) {
        if (at + n > s.size()) {
            ok = false;
            return {};
        }
        const auto out = s.substr(at, n);
        at += n;
        return out;
    }
};

void grow(MapPoint& lo, MapPoint& hi, MapPoint p) {
    lo.x = std::min(lo.x, p.x);
    lo.y = std::min(lo.y, p.y);
    hi.x = std::max(hi.x, p.x);
    hi.y = std::max(hi.y, p.y);
}

} // namespace

bool Atlas::parse(std::string_view bytes) {
    countries_.clear();
    byCode_.clear();
    points_ = 0;
    Reader r{bytes};
    if (r.bytes(4) != "STWM" || r.bytes(1) != std::string_view("\x01", 1)) return false;
    const uint64_t units = r.uv();
    const uint64_t count = r.uv();
    if (!r.ok || units == 0 || units > 100'000 || count > 1000) return false;
    const double perUnit = 1.0 / static_cast<double>(units);
    constexpr float kInf = std::numeric_limits<float>::max();
    MapPoint lo{kInf, kInf}, hi{-kInf, -kInf};
    std::vector<Country> list;
    list.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count && r.ok; ++i) {
        Country c;
        const std::string_view code = r.bytes(2);
        if (code != "--") c.code = std::string(code);
        const int64_t lx = r.sv(), ly = r.sv();
        c.label = project(static_cast<double>(lx) * perUnit, static_cast<double>(ly) * perUnit);
        const uint64_t rings = r.uv();
        if (!r.ok || rings > 10'000) return false;
        c.min = {kInf, kInf};
        c.max = {-kInf, -kInf};
        for (uint64_t k = 0; k < rings && r.ok; ++k) {
            const uint64_t n = r.uv();
            if (!r.ok || n < 3 || n > 1'000'000) return false;
            std::vector<MapPoint> ring;
            ring.reserve(static_cast<size_t>(n));
            int64_t x = 0, y = 0;
            for (uint64_t j = 0; j < n && r.ok; ++j) {
                x += r.sv();
                y += r.sv();
                const MapPoint p = project(static_cast<double>(x) * perUnit, static_cast<double>(y) * perUnit);
                grow(c.min, c.max, p);
                ring.push_back(p);
            }
            points_ += ring.size();
            c.rings.push_back(std::move(ring));
        }
        if (c.rings.empty()) c.min = c.max = c.label;
        grow(lo, hi, c.min);
        grow(lo, hi, c.max);
        list.push_back(std::move(c));
    }
    if (!r.ok || list.empty()) {
        points_ = 0;
        return false;
    }
    countries_ = std::move(list);
    for (size_t i = 0; i < countries_.size(); ++i)
        if (!countries_[i].code.empty()) byCode_.emplace(countries_[i].code, i);
    min_ = lo;
    max_ = hi;
    return true;
}

const Country* Atlas::find(std::string_view code) const {
    const auto it = byCode_.find(std::string(code));
    return it == byCode_.end() ? nullptr : &countries_[it->second];
}

const Country* Atlas::hitTest(MapPoint p, float pointRadius, const std::function<bool(const Country&)>& pointShown) const {
    // Point countries first: their dots are drawn over the shapes around them (San Marino over Italy).
    if (pointRadius > 0) {
        const Country* best = nullptr;
        float bestD = pointRadius * pointRadius;
        for (const auto& c : countries_) {
            if (!c.isPoint() || c.code.empty() || (pointShown && !pointShown(c))) continue;
            const float dx = c.label.x - p.x, dy = c.label.y - p.y, d = dx * dx + dy * dy;
            if (d <= bestD) {
                bestD = d;
                best = &c;
            }
        }
        if (best) return best;
    }
    for (const auto& c : countries_)
        if (!c.isPoint() && c.contains(p)) return c.code.empty() ? nullptr : &c;
    return nullptr;
}

const Atlas& Atlas::embedded() {
    static const Atlas atlas = [] {
        Atlas a;
        a.parse(res::load(L"maps/world.bin"));
        return a;
    }();
    return atlas;
}

// ---- Names ----------------------------------------------------------------------------------------------------------

namespace {
std::vector<std::string_view> splitTabs(std::string_view line) {
    std::vector<std::string_view> out;
    for (size_t at = 0;;) {
        const size_t tab = line.find('\t', at);
        out.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return out;
        at = tab + 1;
    }
}
} // namespace

bool CountryNames::parse(std::string_view tsv) {
    langs_.clear();
    names_.clear();
    if (tsv.substr(0, 3) == "\xEF\xBB\xBF") tsv.remove_prefix(3);
    bool header = true;
    for (size_t at = 0; at < tsv.size();) {
        size_t end = tsv.find('\n', at);
        if (end == std::string_view::npos) end = tsv.size();
        std::string_view line = tsv.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        const auto cells = splitTabs(line);
        if (header) {
            header = false;
            if (cells.empty() || cells[0] != "code") return false;
            for (size_t i = 1; i < cells.size(); ++i) langs_.emplace_back(cells[i]);
            continue;
        }
        if (cells.size() < 2 || cells[0].size() != 2) continue;
        std::vector<std::wstring> names;
        for (size_t i = 1; i < cells.size() && i <= langs_.size(); ++i) names.push_back(toWide(cells[i]));
        names_[std::string(cells[0])] = std::move(names);
    }
    return !langs_.empty() && !names_.empty();
}

std::wstring CountryNames::name(std::string_view code, std::string_view lang) const {
    const auto it = names_.find(std::string(code));
    if (it == names_.end()) return {};
    const auto& names = it->second;
    auto in = [&](std::string_view l) -> std::wstring {
        const auto li = std::find(langs_.begin(), langs_.end(), l);
        const auto i = static_cast<size_t>(li - langs_.begin());
        return li != langs_.end() && i < names.size() ? names[i] : std::wstring();
    };
    if (auto n = in(lang); !n.empty()) return n;
    if (auto n = in("en"); !n.empty()) return n;
    return names.empty() ? std::wstring() : names.front();
}

const CountryNames& CountryNames::embedded() {
    static const CountryNames names = [] {
        CountryNames n;
        n.parse(res::load(L"maps/countries.tsv"));
        return n;
    }();
    return names;
}

std::wstring countryName(std::string_view code) {
    std::wstring n = CountryNames::embedded().name(code, i18n::code());
    return n.empty() ? toWide(code) : n;
}

std::string mapCode(std::string_view code) {
    if (code.size() != 2 || !std::isalpha(static_cast<unsigned char>(code[0])) || !std::isalpha(static_cast<unsigned char>(code[1])))
        return {};
    std::string c(code);
    for (auto& ch : c) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (c == "XG" || c == "DD") return "DE";   // East Germany: Germany today
    for (const char* none : {"XW", "XE", "XU", "SU", "YU", "CS", "XC"})
        if (c == none) return {};
    return c;
}

// ---- The artist -> country store ------------------------------------------------------------------------------------

std::string CountryStore::nameKey(std::string_view name) {
    const std::string k = toUtf8(foldForSearch(toWide(name)));
    return k.empty() ? std::string() : "n:" + k;
}

std::string CountryStore::keyOf(const catalog::ArtistRef& a) { return !a.id.empty() ? a.id : nameKey(a.name); }

void CountryStore::set(const catalog::ArtistRef& a, CountryAnswer answer) {
    auto put = [this](const std::string& k, const CountryAnswer& e) {
        auto& slot = map_[k];
        if (slot.country != e.country || slot.at == 0) ++revision_;
        slot = e;
    };
    if (!a.id.empty()) put(a.id, answer);
    const std::string nk = nameKey(a.name);
    if (nk.empty()) return;
    // A name answer serves every credit of that name; an id's answer only fills a name that has none (namesakes).
    const auto it = map_.find(nk);
    if (a.id.empty() || it == map_.end() || it->second.country.empty()) put(nk, answer);
}

const CountryAnswer* CountryStore::find(const catalog::ArtistRef& a) const {
    if (!a.id.empty())
        if (const auto it = map_.find(a.id); it != map_.end()) return &it->second;
    if (const std::string nk = nameKey(a.name); !nk.empty())
        if (const auto it = map_.find(nk); it != map_.end()) return &it->second;
    return nullptr;
}

bool CountryStore::fresh(const catalog::ArtistRef& a, int64_t now) const {
    const CountryAnswer* e = find(a);
    if (!e || now < e->at) return false;
    return now - e->at < (e->country.empty() ? kKeepUnknown : kKeep);
}

std::string CountryStore::countryOf(const catalog::ArtistRef& a) const {
    const CountryAnswer* e = find(a);
    return e ? e->country : std::string();
}

json CountryStore::toJson() const {
    std::vector<const std::pair<const std::string, CountryAnswer>*> items;
    items.reserve(map_.size());
    for (const auto& kv : map_) items.push_back(&kv);
    std::sort(items.begin(), items.end(), [](auto* a, auto* b) { return a->second.at != b->second.at ? a->second.at > b->second.at : a->first < b->first; });
    if (items.size() > kMaxEntries) items.resize(kMaxEntries);
    json artists = json::object();
    for (const auto* kv : items) {
        json e = {{"c", kv->second.country}, {"t", kv->second.at}};
        if (!kv->second.mbid.empty()) e["m"] = kv->second.mbid;
        artists[kv->first] = std::move(e);
    }
    return json{{"version", 1}, {"artists", std::move(artists)}};
}

void CountryStore::fromJson(const json& j) {
    map_.clear();
    ++revision_;
    const auto artists = j.is_object() ? j.find("artists") : j.end();
    if (!j.is_object() || artists == j.end() || !artists->is_object()) return;
    for (const auto& [k, v] : artists->items()) {
        if (k.empty() || !v.is_object()) continue;
        CountryAnswer e;
        const auto c = v.find("c");
        const auto m = v.find("m");
        const auto t = v.find("t");
        if (c != v.end() && c->is_string()) e.country = mapCode(c->get<std::string>());
        if (m != v.end() && m->is_string()) e.mbid = m->get<std::string>();
        if (t == v.end() || !t->is_number_integer()) continue;
        e.at = t->get<int64_t>();
        map_.emplace(k, std::move(e));
    }
}

bool CountryStore::load(const std::filesystem::path& file) {
    const auto j = safefile::readJson(file);
    fromJson(j ? *j : json::object());
    return j.has_value();
}

bool CountryStore::save(const std::filesystem::path& file) const {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    return safefile::write(file, toJson().dump(-1, ' ', false, json::error_handler_t::replace));
}

// ---- Listening per country ------------------------------------------------------------------------------------------

const CountryTotal* CountryListening::find(std::string_view code) const {
    for (const auto& c : countries)
        if (c.code == code) return &c;
    return nullptr;
}

CountryListening aggregate(const std::vector<StatsArtist>& artists,
                           const std::function<std::string(const catalog::ArtistRef&)>& countryOf, const Atlas& atlas) {
    CountryListening out;
    std::unordered_map<std::string, size_t> at;
    for (const auto& a : artists) {
        if (a.listenedMs <= 0) continue;
        ++out.artists;
        out.totalMs += a.listenedMs;
        const std::string code = countryOf ? countryOf(a.artist) : std::string();
        if (code.empty()) continue;   // not known yet
        if (code == "-" || !atlas.find(code)) {
            ++out.unknownArtists;
            continue;
        }
        ++out.placedArtists;
        out.placedMs += a.listenedMs;
        auto [it, added] = at.emplace(code, out.countries.size());
        if (added) out.countries.push_back({code});
        CountryTotal& t = out.countries[it->second];
        t.listenedMs += a.listenedMs;
        t.streams += a.streams;
        t.artists.push_back({a.artist, a.listenedMs, a.streams});
    }
    for (auto& c : out.countries)
        std::stable_sort(c.artists.begin(), c.artists.end(), [](const auto& x, const auto& y) { return x.listenedMs > y.listenedMs; });
    std::stable_sort(out.countries.begin(), out.countries.end(), [](const auto& x, const auto& y) {
        return x.listenedMs != y.listenedMs ? x.listenedMs > y.listenedMs : x.code < y.code;
    });
    out.maxMs = out.countries.empty() ? 0 : out.countries.front().listenedMs;
    return out;
}

} // namespace st::app::worldmap
