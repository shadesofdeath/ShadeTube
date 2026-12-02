// Concerts and upcoming releases: the model (see ArtistEvents.h).
#include "app/ArtistEvents.h"

#include "app/NewReleases.h"
#include "core/Utf.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <set>

namespace st::app::events {

using json = nlohmann::json;
using namespace catalog;
namespace fs = std::filesystem;

namespace {

int digits(std::string_view s, size_t pos, size_t len) {
    if (s.size() < pos + len) return -1;
    int n = 0;
    for (size_t i = pos; i < pos + len; ++i) {
        if (s[i] < '0' || s[i] > '9') return -1;
        n = n * 10 + (s[i] - '0');
    }
    return n;
}

json imagesJson(const std::vector<Image>& images) {
    json out = json::array();
    for (const auto& im : images) out.push_back({{"url", im.url}, {"w", im.width}, {"h", im.height}});
    return out;
}
std::vector<Image> imagesFromJson(const json& j) {
    std::vector<Image> out;
    if (!j.is_array()) return out;
    for (const auto& im : j)
        if (im.is_object() && im.contains("url") && im["url"].is_string())
            out.push_back({im["url"].get<std::string>(), im.value("w", 0), im.value("h", 0)});
    return out;
}

std::string jstr(const json& j, const char* key) {
    if (!j.is_object()) return {};
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

json albumJson(const Album& a) {
    json artists = json::array();
    for (const auto& r : a.artists) artists.push_back({{"id", r.id}, {"name", r.name}});
    return json{{"id", a.id},     {"name", a.name},          {"type", a.primaryType},
                {"date", a.firstReleaseDate}, {"artists", std::move(artists)}, {"images", imagesJson(a.images)}};
}
Album albumFromJson(const json& j) {
    Album a;
    a.id = jstr(j, "id");
    a.name = jstr(j, "name");
    a.primaryType = jstr(j, "type");
    a.firstReleaseDate = jstr(j, "date");
    if (j.is_object() && j.contains("artists") && j["artists"].is_array())
        for (const auto& r : j["artists"])
            if (r.is_object()) a.artists.push_back({jstr(r, "id"), jstr(r, "name")});
    if (j.is_object() && j.contains("images")) a.images = imagesFromJson(j["images"]);
    return a;
}

json concertJson(const Concert& c) {
    return json{{"id", c.id},       {"title", c.title}, {"at", c.startsAt},          {"city", c.city},
                {"venue", c.venue}, {"festival", c.festival}, {"artists", c.artists}};
}
Concert concertFromJson(const json& j) {
    Concert c;
    c.id = jstr(j, "id");
    c.title = jstr(j, "title");
    c.startsAt = jstr(j, "at");
    c.city = jstr(j, "city");
    c.venue = jstr(j, "venue");
    c.festival = j.is_object() && j.value("festival", false);
    if (j.is_object() && j.contains("artists") && j["artists"].is_array())
        for (const auto& a : j["artists"])
            if (a.is_string()) c.artists.push_back(a.get<std::string>());
    return c;
}

} // namespace

// ---- Time ---------------------------------------------------------------------------------------------------------------

int64_t isoToUnix(std::string_view iso) {
    using namespace std::chrono;
    const int y = digits(iso, 0, 4), mo = digits(iso, 5, 2), d = digits(iso, 8, 2);
    if (y < 0 || mo < 0 || d < 0 || iso.size() < 10 || iso[4] != '-' || iso[7] != '-') return -1;
    const year_month_day ymd{year{y}, month{static_cast<unsigned>(mo)}, day{static_cast<unsigned>(d)}};
    if (!ymd.ok()) return -1;
    int64_t t = sys_days{ymd}.time_since_epoch().count() * 86400;
    if (iso.size() == 10) return t;
    if (iso[10] != 'T' && iso[10] != ' ') return -1;
    const int hh = digits(iso, 11, 2), mm = digits(iso, 14, 2);
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || iso.size() < 16 || iso[13] != ':') return -1;
    t += hh * 3600 + mm * 60;
    size_t p = 16;
    if (iso.size() >= 19 && iso[16] == ':') {
        const int ss = digits(iso, 17, 2);
        if (ss < 0 || ss > 60) return -1;
        t += ss;
        p = 19;
        if (p < iso.size() && iso[p] == '.')   // fractions
            for (++p; p < iso.size() && iso[p] >= '0' && iso[p] <= '9';) ++p;
    }
    if (p == iso.size() || iso[p] == 'Z') return t;
    if (iso[p] != '+' && iso[p] != '-') return -1;
    const int oh = digits(iso, p + 1, 2);
    const int om = iso.size() >= p + 6 && iso[p + 3] == ':' ? digits(iso, p + 4, 2) : iso.size() >= p + 5 ? digits(iso, p + 3, 2) : 0;
    if (oh < 0 || om < 0) return -1;
    const int64_t off = oh * 3600 + om * 60;
    return iso[p] == '+' ? t - off : t + off;
}

Countdown countdown(int64_t seconds) {
    Countdown c;
    if (seconds <= 0) return c;
    const int64_t minutes = (seconds + 59) / 60;   // "0 dk" only when it is out
    c.days = minutes / 1440;
    c.hours = minutes % 1440 / 60;
    c.minutes = minutes % 60;
    return c;
}

// ---- Location -----------------------------------------------------------------------------------------------------------

std::string foldCity(std::string_view city) {
    const std::wstring folded = foldForSearch(toWide(std::string(city)));
    std::wstring out;
    bool space = false;
    for (wchar_t c : folded) {
        const bool letter = std::iswalnum(c) || c > 0x2FF;
        if (!letter) {
            space = !out.empty();
            continue;
        }
        if (space) out.push_back(L' ');
        space = false;
        out.push_back(c);
    }
    return toUtf8(out);
}

std::vector<std::string> parseCities(std::string_view setting) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= setting.size()) {
        size_t end = setting.find_first_of(",;", start);
        if (end == std::string_view::npos) end = setting.size();
        std::string c = foldCity(setting.substr(start, end - start));
        if (!c.empty() && std::find(out.begin(), out.end(), c) == out.end()) out.push_back(std::move(c));
        start = end + 1;
    }
    return out;
}

bool inCities(const Concert& c, const std::vector<std::string>& cities) {
    if (cities.empty() || c.city.empty()) return false;
    const std::string city = foldCity(c.city);
    return std::find(cities.begin(), cities.end(), city) != cities.end();
}

// ---- Store --------------------------------------------------------------------------------------------------------------

ArtistEntry entryFrom(const ArtistPage& page, int64_t now) {
    ArtistEntry e;
    e.id = page.artist.id;
    e.name = page.artist.name;
    e.images = page.artist.images;
    e.concerts = page.concerts;
    e.concertsTotal = page.concertsTotal;
    if (!page.upcoming.id.empty() && !page.upcomingAt.empty()) {
        e.upcoming = page.upcoming;
        e.upcoming.tracks.clear();
        e.upcomingAt = page.upcomingAt;
    }
    e.fetchedAt = now;
    return e;
}

const ArtistEntry* Store::find(const std::string& id) const {
    for (const auto& e : artists)
        if (e.id == id) return &e;
    return nullptr;
}

void Store::put(ArtistEntry e) {
    std::erase_if(artists, [&](const ArtistEntry& x) { return x.id == e.id; });
    artists.insert(artists.begin(), std::move(e));
    if (artists.size() > kMaxEntries) artists.resize(kMaxEntries);
}

json toJson(const Store& s) {
    json artists = json::array();
    for (const auto& e : s.artists) {
        json concerts = json::array();
        for (const auto& c : e.concerts) concerts.push_back(concertJson(c));
        json j{{"id", e.id},         {"name", e.name},          {"images", imagesJson(e.images)},
               {"concerts", std::move(concerts)}, {"concertsTotal", e.concertsTotal}, {"at", e.fetchedAt}};
        if (!e.upcoming.id.empty()) {
            j["upcoming"] = albumJson(e.upcoming);
            j["upcomingAt"] = e.upcomingAt;
        }
        artists.push_back(std::move(j));
    }
    json names = json::object();
    for (const auto& [k, v] : s.spotifyIds) names[k] = {v.first, v.second};
    json mb = json::array();
    for (const auto& a : s.mbUpcoming) mb.push_back(albumJson(a));
    return json{{"v", 1},           {"scannedAt", s.scannedAt}, {"retryAt", s.retryAt}, {"autoCity", s.autoCity},
                {"artists", std::move(artists)}, {"names", std::move(names)}, {"mbUpcoming", std::move(mb)}};
}

Store storeFromJson(const json& j) {
    Store s;
    if (!j.is_object() || j.value("v", 0) != 1) return s;
    s.scannedAt = j.value("scannedAt", int64_t{0});
    s.retryAt = j.value("retryAt", int64_t{0});
    s.autoCity = jstr(j, "autoCity");
    if (j.contains("artists") && j["artists"].is_array())
        for (const auto& a : j["artists"]) {
            if (!a.is_object()) continue;
            ArtistEntry e;
            e.id = jstr(a, "id");
            if (e.id.rfind("spotify:artist:", 0) != 0) continue;
            e.name = jstr(a, "name");
            if (a.contains("images")) e.images = imagesFromJson(a["images"]);
            if (a.contains("concerts") && a["concerts"].is_array())
                for (const auto& c : a["concerts"]) {
                    Concert concert = concertFromJson(c);
                    if (!concert.id.empty() && isoToUnix(concert.startsAt) >= 0) e.concerts.push_back(std::move(concert));
                }
            e.concertsTotal = a.value("concertsTotal", 0);
            if (a.contains("upcoming") && a["upcoming"].is_object()) {
                e.upcoming = albumFromJson(a["upcoming"]);
                e.upcomingAt = jstr(a, "upcomingAt");
                if (e.upcoming.id.empty() || isoToUnix(e.upcomingAt) < 0) e.upcoming = {}, e.upcomingAt.clear();
            }
            e.fetchedAt = a.value("at", int64_t{0});
            if (!s.find(e.id) && s.artists.size() < kMaxEntries) s.artists.push_back(std::move(e));
        }
    if (j.contains("names") && j["names"].is_object())
        for (const auto& [k, v] : j["names"].items())
            if (v.is_array() && v.size() == 2 && v[0].is_string() && v[1].is_number_integer())
                s.spotifyIds[k] = {v[0].get<std::string>(), v[1].get<int64_t>()};
    if (j.contains("mbUpcoming") && j["mbUpcoming"].is_array())
        for (const auto& a : j["mbUpcoming"]) {
            Album al = albumFromJson(a);
            if (!al.id.empty() && !al.firstReleaseDate.empty()) s.mbUpcoming.push_back(std::move(al));
        }
    return s;
}

Store load(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return {};
    const json j = json::parse(f, nullptr, false);
    return storeFromJson(j);
}

bool save(const Store& s, const fs::path& file) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path tmp = fs::path(file).concat(L".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << toJson(s).dump(1);
        if (!f) return false;
    }
    fs::rename(tmp, file, ec);
    return !ec;
}

// ---- Shelves ------------------------------------------------------------------------------------------------------------

std::vector<NearbyConcert> nearby(const Store& s, const std::vector<std::string>& cities, int64_t now, size_t max) {
    std::vector<NearbyConcert> out;
    if (cities.empty()) return out;
    std::set<std::string> seen;
    for (const auto& e : s.artists)
        for (const auto& c : e.concerts) {
            const int64_t when = isoToUnix(c.startsAt);
            if (when < 0 || when + 3 * 3600 < now || !inCities(c, cities) || !seen.insert(c.id).second) continue;
            out.push_back({c, e.id, e.name, e.images, when});
        }
    std::stable_sort(out.begin(), out.end(), [](const NearbyConcert& a, const NearbyConcert& b) { return a.when < b.when; });
    if (out.size() > max) out.resize(max);
    return out;
}

bool dateAhead(const std::string& date, int64_t today) {
    if (date.size() == 10) return releases::dayNumber(date) > today;
    const int64_t todayStart = today;
    if (date.size() == 7) {   // the month must start after this month
        const int64_t first = releases::dayNumber(date);
        if (first < 0) return false;
        // The first of the month after `date`'s month must be beyond today's month: compare months.
        const int y = digits(date, 0, 4), m = digits(date, 5, 2);
        using namespace std::chrono;
        const year_month_day t{sys_days{days{todayStart}}};
        return y > static_cast<int>(t.year()) || (y == static_cast<int>(t.year()) && m > static_cast<int>(static_cast<unsigned>(t.month())));
    }
    if (date.size() == 4) {
        const int y = digits(date, 0, 4);
        using namespace std::chrono;
        const year_month_day t{sys_days{days{todayStart}}};
        return y > static_cast<int>(t.year());
    }
    return false;
}

std::string isoDay(int64_t day) {
    using namespace std::chrono;
    const year_month_day d{sys_days{days{day}}};
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", static_cast<int>(d.year()), static_cast<unsigned>(d.month()),
                  static_cast<unsigned>(d.day()));
    return buf;
}

std::vector<UpcomingRelease> upcoming(const Store& s, int64_t now, int64_t today, size_t max) {
    std::vector<UpcomingRelease> out;
    std::set<std::string> seen;
    auto key = [](const Album& a) {
        return foldName(a.name) + "|" + (a.artists.empty() ? std::string() : foldName(a.artists[0].name));
    };
    for (const auto& e : s.artists) {
        if (e.upcoming.id.empty()) continue;
        const int64_t when = isoToUnix(e.upcomingAt);
        if (when <= now || !seen.insert(key(e.upcoming)).second) continue;
        out.push_back({e.upcoming, e.upcomingAt, when});
    }
    for (const auto& a : s.mbUpcoming) {
        if (!dateAhead(a.firstReleaseDate, today) || !seen.insert(key(a)).second) continue;
        const int64_t when = isoToUnix(a.firstReleaseDate.size() == 10 ? a.firstReleaseDate
                                       : a.firstReleaseDate.size() == 7 ? a.firstReleaseDate + "-01"
                                                                        : a.firstReleaseDate + "-01-01");
        out.push_back({a, a.firstReleaseDate, when});
    }
    std::stable_sort(out.begin(), out.end(), [](const UpcomingRelease& a, const UpcomingRelease& b) { return a.when < b.when; });
    if (out.size() > max) out.resize(max);
    return out;
}

std::optional<UpcomingRelease> upcomingOf(const ArtistPage& page, int64_t today) {
    if (!page.upcoming.id.empty() && !page.upcomingAt.empty()) {
        const int64_t when = isoToUnix(page.upcomingAt);
        if (when > 0) return UpcomingRelease{page.upcoming, page.upcomingAt, when};
    }
    std::optional<UpcomingRelease> best;
    for (const auto* list : {&page.albums, &page.singles, &page.other})
        for (const auto& a : *list) {
            if (!dateAhead(a.firstReleaseDate, today)) continue;
            const std::string day = a.firstReleaseDate.size() == 10 ? a.firstReleaseDate
                                    : a.firstReleaseDate.size() == 7 ? a.firstReleaseDate + "-01"
                                                                     : a.firstReleaseDate + "-01-01";
            const int64_t when = isoToUnix(day);
            if (when > 0 && (!best || when < best->when)) best = UpcomingRelease{a, a.firstReleaseDate, when};
        }
    return best;
}

} // namespace st::app::events
