// Concerts and announced releases (docs/DEVELOPMENT.md, "Concerts and upcoming releases"): the artist overview's
// goods.concerts and preReleaseV2, the web player's "ArtistConcerts" list and one concert's ticket offers. Part of Api
// (SpotifyApi.h); the parsers are static so tests feed them recorded answers. Every query here also answers a
// logged-out (anonymous web-player) token, measured 2026-12-02.
#include "spotify/SpotifyApi.h"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace st::spotify {
namespace {

using json = nlohmann::json;

// Small JSON helpers that never throw on unexpected shapes (as in SpotifyApi.cpp).
const json& at(const json& j, const char* key) {
    static const json null;
    if (j.is_object()) {
        auto it = j.find(key);
        if (it != j.end()) return *it;
    }
    return null;
}
std::string str(const json& j, const char* key) {
    const json& v = at(j, key);
    return v.is_string() ? v.get<std::string>() : std::string{};
}

std::vector<Image> imagesFrom(const json& sources) {
    std::vector<Image> out;
    if (!sources.is_array()) return out;
    for (const auto& s : sources) {
        Image im;
        im.url = str(s, "url");
        if (at(s, "width").is_number()) im.width = at(s, "width").get<int>();
        if (at(s, "height").is_number()) im.height = at(s, "height").get<int>();
        if (!im.url.empty()) out.push_back(std::move(im));
    }
    return out;
}

std::string trim(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// {uri, title, festival, startDateIsoString, location {city, name}, artists {items [{data {profile {name}}}]}}.
// An entry without a concert URI or a date is dropped.
bool concertFrom(const json& d, Concert& c) {
    c.id = str(d, "uri");
    if (c.id.rfind("spotify:concert:", 0) != 0) return false;
    c.startsAt = str(d, "startDateIsoString");
    if (c.startsAt.size() < 10) return false;
    c.title = trim(str(d, "title"));
    const json& loc = at(d, "location");
    c.city = trim(str(loc, "city"));
    c.venue = trim(str(loc, "name"));
    c.festival = at(d, "festival").is_boolean() && at(d, "festival").get<bool>();
    if (const json& items = at(at(d, "artists"), "items"); items.is_array())
        for (const auto& a : items) {
            const json& ad = at(a, "data").is_object() ? at(a, "data") : a;
            if (std::string name = trim(str(at(ad, "profile"), "name")); !name.empty()) c.artists.push_back(std::move(name));
        }
    return true;
}

// {items [{data: concert}]} -> concerts, soonest first (the ISO strings of one artist's dates sort by their date; a
// tour across time zones can be off by hours at most), each once.
std::vector<Concert> concertList(const json& list) {
    std::vector<Concert> out;
    const json& items = at(list, "items");
    if (!items.is_array()) return out;
    for (const auto& it : items) {
        const json& d = at(it, "data").is_object() ? at(it, "data") : it;
        const std::string tn = str(d, "__typename");
        if (!tn.empty() && tn != "ConcertV2" && tn != "Concert") continue;   // errors, other goods
        Concert c;
        if (!concertFrom(d, c)) continue;
        if (std::any_of(out.begin(), out.end(), [&](const Concert& x) { return x.id == c.id; })) continue;
        out.push_back(std::move(c));
    }
    std::stable_sort(out.begin(), out.end(), [](const Concert& a, const Concert& b) {
        return a.startsAt.substr(0, 16) < b.startsAt.substr(0, 16);
    });
    return out;
}

std::string releaseKind(const std::string& type) {
    if (type == "SINGLE") return "Single";
    if (type == "EP") return "EP";
    if (type == "COMPILATION") return "Compilation";
    return "Album";
}

} // namespace

std::vector<Concert> Api::parseOverviewConcerts(const json& artistUnion, int* total) {
    const json& concerts = at(at(artistUnion, "goods"), "concerts");
    auto out = concertList(concerts);
    if (total) {
        const json& n = at(concerts, "totalCount");
        *total = n.is_number_integer() ? std::max(n.get<int>(), static_cast<int>(out.size())) : static_cast<int>(out.size());
    }
    return out;
}

Album Api::parseOverviewPreRelease(const json& artistUnion, std::string* when) {
    Album a;
    std::string iso;
    const json& v2 = at(at(artistUnion, "preReleaseV2"), "data");
    if (str(v2, "__typename") == "Album" || (!v2.is_null() && str(v2, "__typename").empty() && v2.is_object())) {
        a.id = str(v2, "uri");
        a.name = trim(str(v2, "name"));
        a.primaryType = releaseKind(str(v2, "type"));
        a.images = imagesFrom(at(at(v2, "coverArt"), "sources"));
        iso = str(at(v2, "preReleaseEndDateTime"), "isoString");
        if (const json& items = at(at(v2, "artists"), "items"); items.is_array())
            for (const auto& it : items) {
                const json& d = at(it, "data").is_object() ? at(it, "data") : it;
                if (!str(d, "uri").empty()) a.artists.push_back({str(d, "uri"), str(at(d, "profile"), "name")});
            }
    }
    if (a.id.empty()) {   // the older field: a spotify:prerelease: page
        const json& pre = at(artistUnion, "preRelease");
        const json& content = at(pre, "preReleaseContent");
        if (pre.is_object() && content.is_object()) {
            a.id = str(pre, "uri").empty() ? str(content, "uri") : str(pre, "uri");
            a.name = trim(str(content, "name"));
            a.primaryType = releaseKind(str(content, "type"));
            a.images = imagesFrom(at(at(content, "coverArt"), "sources"));
            iso = str(at(pre, "releaseDate"), "isoString");
            if (const json& items = at(at(content, "artists"), "items"); items.is_array())
                for (const auto& it : items) {
                    const json& d = at(it, "data").is_object() ? at(it, "data") : it;
                    if (!str(d, "uri").empty()) a.artists.push_back({str(d, "uri"), str(at(d, "profile"), "name")});
                }
        }
    }
    if (a.id.empty() || a.name.empty() || iso.size() < 10) return {};
    if (a.artists.empty()) {
        const std::string uri = str(artistUnion, "uri");
        const std::string name = str(at(artistUnion, "profile"), "name");
        if (!uri.empty() || !name.empty()) a.artists.push_back({uri, name});
    }
    a.firstReleaseDate = iso.substr(0, 10);
    if (when) *when = iso;
    return a;
}

Api::ArtistConcerts Api::parseArtistConcerts(const json& data) {
    ArtistConcerts out;
    // {artistUnion, concerts {concerts {items}}, nearby {concerts {items}, locationName}}
    out.concerts = concertList(at(at(data, "concerts"), "concerts"));
    const json& nearby = at(data, "nearby");
    out.nearby = concertList(at(nearby, "concerts"));
    out.nearbyLocation = trim(str(nearby, "locationName"));
    return out;
}

Api::ArtistConcerts Api::artistConcerts(const std::string& artistUri, bool includeNearby, const CT& ct) {
    const json vars{{"artistUri", artistUri}, {"geoHash", nullptr}, {"includeNearby", includeNearby}};
    return parseArtistConcerts(query("ArtistConcerts", vars, ct));
}

std::vector<Api::TicketOffer> Api::parseConcertOffers(const json& data) {
    std::vector<TicketOffer> out;
    const json& items = at(at(at(data, "concert"), "offers"), "items");
    if (!items.is_array()) return out;
    for (const auto& o : items) {
        TicketOffer t;
        t.url = str(o, "url");
        if (t.url.rfind("https://", 0) != 0 && t.url.rfind("http://", 0) != 0) continue;
        t.provider = trim(str(o, "providerName"));
        t.soldOut = str(o, "availability") == "SOLD_OUT";
        out.push_back(std::move(t));
    }
    std::stable_sort(out.begin(), out.end(), [](const TicketOffer& a, const TicketOffer& b) { return !a.soldOut && b.soldOut; });
    return out;
}

std::vector<Api::TicketOffer> Api::concertOffers(const std::string& concertUri, const CT& ct) {
    const json vars{{"uri", concertUri}, {"authenticated", false}};
    return parseConcertOffers(query("concert", vars, ct));
}

} // namespace st::spotify
