#include "musicbrainz/Parse.h"

#include "core/Http.h"
#include "core/Utf.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace st::mb::detail {

namespace {

const json& nullJson() {
    static const json n = nullptr;
    return n;
}
const json& emptyArray() {
    static const json a = json::array();
    return a;
}

std::string asciiLower(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string trim(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

bool containsWord(const std::string& haystackLower, std::string_view needle) {
    return haystackLower.find(needle) != std::string::npos;
}

// Versions that usually aren't what someone means when they search for / play "the song".
bool isAlternateVersion(const std::string& titleLower) {
    static constexpr std::array<std::string_view, 12> kMarkers = {
        "remix", " mix)", " mix]", "karaoke", "instrumental", "live", "acoustic", "akustik",
        "cover", "version)", "edit)", "remaster"};
    for (auto m : kMarkers)
        if (containsWord(titleLower, m)) return true;
    return false;
}

std::string percentDecode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::vector<std::string> strArray(const json& a) {
    std::vector<std::string> out;
    if (!a.is_array()) return out;
    for (const auto& v : a)
        if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

bool isExcludedSecondary(const std::string& t) {
    const std::string l = asciiLower(t);
    return l == "compilation" || l == "live" || l == "remix" || l == "dj-mix" || l == "demo";
}

// LB rows credit artists as {artist_mbids: [...], artist_name: "A feat. B"}.
std::vector<ArtistRef> lbArtists(const json& row, std::string_view nameKey) {
    std::vector<ArtistRef> out;
    const auto mbids = strArray(get(row, "artist_mbids"));
    std::string name = str(row, nameKey);
    if (name.empty()) name = str(row, "artist_name");
    std::string id = mbids.empty() ? str(row, "artist_mbid") : mbids.front();
    if (!name.empty() || !id.empty()) out.push_back({std::move(id), std::move(name)});
    return out;
}

const json& lbPayloadList(const json& root, std::string_view key) {
    if (root.is_array()) return root;
    const json& p = get(root, "payload");
    const json& inner = get(p.is_null() ? root : p, key);
    return inner.is_array() ? inner : emptyArray();
}

int primaryRank(const json& rg) {
    const std::string pt = asciiLower(str(rg, "primary-type"));
    const bool clean = arr(rg, "secondary-types").empty();
    if (pt == "album" && clean) return 0;
    if ((pt == "single" || pt == "ep") && clean) return 1;
    if (pt == "album") return 2;
    return 3;
}

} // namespace

// ---- accessors -----------------------------------------------------------------------------------------------
const json& get(const json& j, std::string_view key) {
    if (!j.is_object()) return nullJson();
    auto it = j.find(key);
    return it == j.end() ? nullJson() : *it;
}

std::string str(const json& j, std::string_view key) {
    const json& v = get(j, key);
    return v.is_string() ? v.get<std::string>() : std::string{};
}

int64_t num(const json& j, std::string_view key, int64_t def) {
    const json& v = get(j, key);
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number()) return static_cast<int64_t>(v.get<double>());
    if (v.is_string()) {
        try {
            return std::stoll(v.get<std::string>());
        } catch (...) {
        }
    }
    return def;
}

const json& arr(const json& j, std::string_view key) {
    const json& v = get(j, key);
    return v.is_array() ? v : emptyArray();
}

// ---- queries -------------------------------------------------------------------------------------------------
bool hasFieldPrefix(std::string_view q) {
    static const std::unordered_set<std::string> kFields = {
        "tag", "artist", "artistname", "arid", "alias", "country", "releasegroup", "release", "recording",
        "rgid", "reid", "rid", "primarytype", "secondarytype", "type", "status", "date", "firstreleasedate",
        "creditname", "isrc", "dur", "qdur", "tnum", "tracks", "gender", "area", "begin", "end", "label",
        "format", "comment", "sortname", "ipi", "isni", "lang", "script", "video", "position", "barcode",
        "catno", "tid", "mbid", "releaseaccent", "recordingaccent", "artistaccent", "releasegroupaccent"};
    for (size_t i = 0; i < q.size(); ++i) {
        const bool boundary = i == 0 || std::isspace(static_cast<unsigned char>(q[i - 1])) || q[i - 1] == '(' ||
                              q[i - 1] == '+' || q[i - 1] == '-' || q[i - 1] == '!';
        if (!boundary || !std::isalpha(static_cast<unsigned char>(q[i]))) continue;
        size_t j = i;
        while (j < q.size() && (std::isalpha(static_cast<unsigned char>(q[j])) || q[j] == '-' || q[j] == '_')) ++j;
        if (j < q.size() && q[j] == ':' && kFields.contains(asciiLower(std::string(q.substr(i, j - i))))) return true;
    }
    return false;
}

std::string luceneEscape(std::string_view text) {
    static constexpr std::string_view kSpecial = "+-&|!(){}[]^\"~*?:\\/";
    std::string out;
    out.reserve(text.size() + 8);
    for (char c : text) {
        if (kSpecial.find(c) != std::string_view::npos) out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

static std::string prepared(const std::string& q) {
    // Lowercase ASCII so user-typed AND/OR/NOT are plain words, then escape.
    return luceneEscape(asciiLower(trim(q)));
}

std::string artistQuery(const std::string& q) {
    if (hasFieldPrefix(q)) return q;
    const std::string e = prepared(q);
    if (e.empty()) return {};
    return "artist:\"" + e + "\"^3 OR artist:(" + e + ") OR alias:(" + e + ")";
}

std::string releaseGroupQuery(const std::string& q) {
    if (hasFieldPrefix(q)) return q;
    const std::string e = prepared(q);
    if (e.empty()) return {};
    return "(releasegroup:(" + e + ") OR artist:(" + e +
           ")) AND status:official AND (primarytype:album OR primarytype:ep OR primarytype:single)";
}

std::string recordingQuery(const std::string& q) {
    if (hasFieldPrefix(q)) return q;
    const std::string e = prepared(q);
    if (e.empty()) return {};
    return "(recording:(" + e + ") OR artist:(" + e + ")) AND video:false";
}

// ---- MusicBrainz entities ------------------------------------------------------------------------------------
std::vector<ArtistRef> parseArtistCredit(const json& credit) {
    std::vector<ArtistRef> out;
    if (!credit.is_array()) return out;
    for (const auto& c : credit) {
        const json& a = get(c, "artist");
        ArtistRef ref{str(a, "id"), str(c, "name")};
        if (ref.name.empty()) ref.name = str(a, "name");
        if (!ref.name.empty() || !ref.id.empty()) out.push_back(std::move(ref));
    }
    return out;
}

std::vector<std::string> parseTags(const json& entity, size_t max) {
    std::vector<std::pair<int64_t, std::string>> tags;
    for (const auto& t : arr(entity, "tags")) {
        std::string name = str(t, "name");
        const int64_t count = num(t, "count");
        if (!name.empty() && count >= 0) tags.emplace_back(count, std::move(name));
    }
    std::stable_sort(tags.begin(), tags.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::string> out;
    for (auto& [c, n] : tags) {
        if (out.size() >= max) break;
        out.push_back(std::move(n));
    }
    return out;
}

std::vector<std::string> parseGenres(const json& entity, size_t max) {
    std::vector<std::pair<int64_t, std::string>> genres;
    for (const auto& g : arr(entity, "genres")) {
        std::string name = str(g, "name");
        const int64_t count = num(g, "count");
        if (!name.empty() && count >= 1) genres.emplace_back(count, std::move(name));
    }
    std::stable_sort(genres.begin(), genres.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::string> out;
    for (auto& [c, n] : genres) {
        if (out.size() >= max || c * 4 < genres.front().first) break;
        out.push_back(std::move(n));
    }
    return out;
}

std::string pickArtistByName(const json& root, const std::string& name) {
    const std::wstring want = foldForSearch(toWide(name));
    std::string best;
    int64_t bestVotes = 0;
    for (const auto& a : arr(root, "artists")) {
        if (num(a, "score") < 90 || foldForSearch(toWide(str(a, "name"))) != want) continue;
        int64_t votes = 0;
        for (const auto& t : arr(a, "tags")) votes += std::max<int64_t>(0, num(t, "count"));
        if (votes > bestVotes) {
            bestVotes = votes;
            best = str(a, "id");
        }
    }
    return best;
}

Artist parseArtist(const json& a) {
    Artist r;
    r.id = str(a, "id");
    r.name = str(a, "name");
    r.type = str(a, "type");
    r.country = str(a, "country");
    if (r.country.empty()) {
        const auto codes = strArray(get(get(a, "area"), "iso-3166-1-codes"));
        if (!codes.empty()) r.country = codes.front();
    }
    r.disambiguation = str(a, "disambiguation");
    const std::string begin = str(get(a, "life-span"), "begin");
    r.beginYear = begin.substr(0, std::min<size_t>(4, begin.size()));
    r.tags = parseTags(a);
    return r;
}

std::vector<Artist> parseArtistSearch(const json& root, int limit) {
    std::vector<Artist> out;
    for (const auto& a : arr(root, "artists")) {
        if (static_cast<int>(out.size()) >= limit) break;
        Artist artist = parseArtist(a);
        if (!artist.id.empty() && !artist.name.empty()) out.push_back(std::move(artist));
    }
    return out;
}

std::string wikidataId(const json& artistLookup) {
    for (const auto& rel : arr(artistLookup, "relations")) {
        if (asciiLower(str(rel, "type")) != "wikidata") continue;
        const std::string url = str(get(rel, "url"), "resource");
        const auto slash = url.find_last_of('/');
        std::string id = slash == std::string::npos ? url : url.substr(slash + 1);
        if (id.size() > 1 && (id[0] == 'Q' || id[0] == 'q')) return id;
    }
    return {};
}

std::string commonsFileFromRels(const json& artistLookup) {
    for (const auto& rel : arr(artistLookup, "relations")) {
        if (asciiLower(str(rel, "type")) != "image") continue;
        const std::string url = str(get(rel, "url"), "resource");
        if (url.find("commons.wikimedia.org") == std::string::npos) continue;
        const auto pos = url.find("File:");
        if (pos != std::string::npos) return percentDecode(url.substr(pos + 5));
    }
    return {};
}

std::string wikidataImageFile(const json& entityData) {
    const json& entities = get(entityData, "entities");
    if (!entities.is_object() || entities.empty()) return {};
    const auto first = entities.begin();   // not a temporary in the call: GCC's -Wdangling-reference
    const json& claims = arr(get(first.value(), "claims"), "P18");
    std::string normal;
    for (const auto& c : claims) {
        const std::string rank = str(c, "rank");
        if (rank == "deprecated") continue;
        const json& value = get(get(get(c, "mainsnak"), "datavalue"), "value");
        if (!value.is_string()) continue;
        if (rank == "preferred") return value.get<std::string>();
        if (normal.empty()) normal = value.get<std::string>();
    }
    return normal;
}

std::vector<Image> commonsImages(const std::string& fileName) {
    if (fileName.empty()) return {};
    std::string f = fileName;
    std::replace(f.begin(), f.end(), ' ', '_');
    const std::string base = "https://commons.wikimedia.org/wiki/Special:FilePath/" + http::urlEncode(f) + "?width=";
    return {{base + "250", 250, 0}, {base + "500", 500, 0}, {base + "1000", 1000, 0}};
}

std::vector<ArtistLink> parseArtistLinks(const json& artistLookup) {
    // The host ("www.instagram.com" -> "instagram.com"), lower case.
    auto hostOf = [](const std::string& url) {
        size_t start = url.find("://");
        start = start == std::string::npos ? 0 : start + 3;
        const size_t end = url.find_first_of("/?#", start);
        std::string host = asciiLower(url.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (host.rfind("www.", 0) == 0) host = host.substr(4);
        if (host.rfind("m.", 0) == 0) host = host.substr(2);
        return host;
    };
    auto on = [](const std::string& host, const char* domain) {
        const std::string d = domain;
        return host == d || (host.size() > d.size() && host.compare(host.size() - d.size(), d.size(), d) == 0 &&
                             host[host.size() - d.size() - 1] == '.');
    };
    std::vector<ArtistLink> out;
    for (const auto& rel : arr(artistLookup, "relations")) {
        if (get(rel, "ended").is_boolean() && get(rel, "ended").get<bool>()) continue;
        const std::string type = asciiLower(str(rel, "type"));
        const std::string url = str(get(rel, "url"), "resource");
        if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) continue;
        const std::string host = hostOf(url);
        std::string kind;
        if (type == "official homepage") kind = "website";
        else if (on(host, "instagram.com")) kind = "instagram";
        else if (on(host, "twitter.com") || on(host, "x.com")) kind = "twitter";
        else if (on(host, "facebook.com")) kind = "facebook";
        else if (on(host, "youtube.com") || on(host, "youtu.be")) kind = "youtube";
        else if (on(host, "tiktok.com")) kind = "tiktok";
        else if (on(host, "soundcloud.com")) kind = "soundcloud";
        else if (on(host, "bandcamp.com")) kind = "bandcamp";
        if (kind.empty()) continue;
        if (std::any_of(out.begin(), out.end(), [&](const ArtistLink& l) { return l.kind == kind; })) continue;
        out.push_back({kind, url});
        if (out.size() >= 8) break;
    }
    return out;
}

std::string wikipediaTitle(const json& entityData, const std::string& wiki) {
    const json& entities = get(entityData, "entities");
    if (!entities.is_object() || entities.empty()) return {};
    return str(get(get(entities.begin().value(), "sitelinks"), wiki), "title");
}

WikiSummary parseWikipediaSummary(const json& summary) {
    if (str(summary, "type") == "disambiguation") return {};
    WikiSummary s;
    s.text = str(summary, "extract");
    s.url = str(get(get(summary, "content_urls"), "desktop"), "page");
    // Trim, and keep paragraphs one per line.
    while (!s.text.empty() && std::isspace(static_cast<unsigned char>(s.text.back()))) s.text.pop_back();
    size_t lead = 0;
    while (lead < s.text.size() && std::isspace(static_cast<unsigned char>(s.text[lead]))) ++lead;
    s.text.erase(0, lead);
    if (s.text.empty()) return {};
    return s;
}

Album parseReleaseGroup(const json& rg) {
    Album a;
    a.id = str(rg, "id");
    a.name = str(rg, "title");
    a.primaryType = str(rg, "primary-type");
    a.secondaryTypes = strArray(get(rg, "secondary-types"));
    a.artists = parseArtistCredit(get(rg, "artist-credit"));
    a.firstReleaseDate = str(rg, "first-release-date");
    a.images = coverArt(a.id);
    return a;
}

std::vector<Album> parseReleaseGroupSearch(const json& root, bool freeText, int limit) {
    struct Ranked {
        Album album;
        double rank;
    };
    std::vector<Ranked> ranked;
    for (const auto& rg : arr(root, "release-groups")) {
        Album a = parseReleaseGroup(rg);
        if (a.id.empty()) continue;
        const std::string pt = asciiLower(a.primaryType);
        if (freeText && pt != "album" && pt != "ep" && pt != "single") continue;
        double rank = static_cast<double>(num(rg, "score"));
        rank += 6.0 * std::log2(1.0 + static_cast<double>(num(rg, "count")));
        if (!a.secondaryTypes.empty()) rank -= 8.0;
        ranked.push_back({std::move(a), rank});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked& x, const Ranked& y) { return x.rank > y.rank; });
    std::vector<Album> out;
    for (auto& r : ranked) {
        if (static_cast<int>(out.size()) >= limit) break;
        out.push_back(std::move(r.album));
    }
    return out;
}

std::vector<Album> parseReleaseGroupBrowse(const json& root) {
    std::vector<Album> out;
    for (const auto& rg : arr(root, "release-groups")) {
        Album a = parseReleaseGroup(rg);
        if (!a.id.empty()) out.push_back(std::move(a));
    }
    return out;
}

bool isOtherRelease(const Album& a) {
    for (const auto& t : a.secondaryTypes)
        if (isExcludedSecondary(t)) return true;
    return false;
}

void sortNewestFirst(std::vector<Album>& albums) {
    std::stable_sort(albums.begin(), albums.end(), [](const Album& x, const Album& y) {
        if (x.firstReleaseDate.empty() != y.firstReleaseDate.empty()) return y.firstReleaseDate.empty();
        return x.firstReleaseDate > y.firstReleaseDate;   // ISO dates compare lexicographically
    });
}

// ---- recordings ----------------------------------------------------------------------------------------------
std::vector<RecordingHit> parseRecordingHits(const json& root) {
    std::vector<RecordingHit> out;
    for (const auto& r : arr(root, "recordings")) {
        RecordingHit h;
        h.track.id = str(r, "id");
        h.track.name = str(r, "title");
        if (h.track.id.empty() || h.track.name.empty()) continue;
        h.track.durationMs = static_cast<int>(num(r, "length"));
        h.track.artists = parseArtistCredit(get(r, "artist-credit"));
        h.score = static_cast<double>(num(r, "score"));
        for (const auto& isrc : arr(r, "isrcs"))
            if (isrc.is_string()) h.isrcs.push_back(isrc.get<std::string>());

        const json& releases = arr(r, "releases");
        h.releaseCount = static_cast<int>(releases.size());
        const json* best = nullptr;
        int bestRank = 1 << 20;
        for (const auto& rel : releases) {
            const bool official = asciiLower(str(rel, "status")) == "official";
            h.official = h.official || official;
            const json& rg = get(rel, "release-group");
            if (str(rg, "id").empty()) continue;
            const int rank = primaryRank(rg) + (official ? 0 : 10);
            if (rank < bestRank) {
                bestRank = rank;
                best = &rg;
            }
        }
        if (best) {
            h.track.album.id = str(*best, "id");
            h.track.album.name = str(*best, "title");
            h.track.album.images = coverArt(h.track.album.id);
        }
        out.push_back(std::move(h));
    }
    return out;
}

std::vector<Track> rankRecordingSearch(std::vector<RecordingHit> hits, const std::string& query, bool freeText,
                                       int limit) {
    // Official-only when that leaves anything.
    if (std::any_of(hits.begin(), hits.end(), [](const RecordingHit& h) { return h.official; }))
        std::erase_if(hits, [](const RecordingHit& h) { return !h.official; });

    const std::string q = asciiLower(trim(query));
    struct Ranked {
        RecordingHit* hit;
        double rank;
        std::string key;
    };
    std::vector<Ranked> ranked;
    for (auto& h : hits) {
        const std::string titleLower = asciiLower(h.track.name);
        const std::string artistLower = asciiLower(h.track.artistLine());
        double rank = h.score + 8.0 * std::log2(1.0 + h.releaseCount);
        if (freeText) {
            for (const auto& a : h.track.artists)
                if (asciiLower(a.name) == q) rank += 25.0;
            if (isAlternateVersion(titleLower) && !isAlternateVersion(q + ")")) rank -= 15.0;
        }
        if (h.track.durationMs <= 0) rank -= 5.0;
        ranked.push_back({&h, rank, titleLower + "\x1f" + artistLower});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) { return a.rank > b.rank; });

    std::vector<Track> out;
    std::unordered_map<std::string, size_t> seen;
    for (auto& r : ranked) {
        if (auto it = seen.find(r.key); it != seen.end()) {
            Track& kept = out[it->second];
            if (kept.durationMs <= 0 && r.hit->track.durationMs > 0) kept.durationMs = r.hit->track.durationMs;
            if (kept.album.id.empty() && !r.hit->track.album.id.empty()) kept.album = r.hit->track.album;
            continue;
        }
        if (static_cast<int>(out.size()) >= limit) continue;   // keep scanning to fill gaps of kept rows
        seen.emplace(r.key, out.size());
        out.push_back(std::move(r.hit->track));
    }
    return out;
}

// ---- credits -------------------------------------------------------------------------------------------------
namespace {

// Attributes of an instrument / vocal / producer relationship that qualify it rather than name an instrument.
bool modifierAttribute(const std::string& a) {
    static const std::unordered_set<std::string> kModifiers = {"guest", "solo", "additional", "minor", "co",
                                                               "executive", "assistant", "associate", "task"};
    return kModifiers.contains(asciiLower(a));
}

bool hasAttribute(const std::vector<std::string>& attrs, std::string_view a) {
    return std::any_of(attrs.begin(), attrs.end(), [&](const std::string& x) { return asciiLower(x) == a; });
}

// One artist relationship of the recording or of one of its works.
void addArtistRelation(Credits& c, const json& rel) {
    const json& artist = get(rel, "artist");
    std::string name = str(rel, "target-credit");
    if (name.empty()) name = str(artist, "name");
    const std::string id = str(artist, "id");
    const std::string type = asciiLower(str(rel, "type"));
    const auto attrs = strArray(get(rel, "attributes"));
    using G = CreditGroup;
    auto named = [&](std::string_view fallback, G group) {   // the attributes that name something, else `fallback`
        bool any = false;
        for (const auto& a : attrs) {
            if (modifierAttribute(a)) continue;
            c.add(name, id, a, group);
            any = true;
        }
        if (!any) c.add(name, id, fallback, group);
    };
    if (type == "instrument") named("instrument", G::Performers);
    else if (type == "vocal") named("vocals", G::Performers);
    else if (type == "performer") c.add(name, id, "performer", G::Performers);
    else if (type == "performing orchestra") c.add(name, id, "orchestra", G::Performers);
    else if (type == "conductor" || type == "chorus master" || type == "concertmaster") c.add(name, id, type, G::Performers);
    else if (type == "composer" || type == "lyricist" || type == "writer" || type == "librettist" || type == "translator")
        c.add(name, id, type, G::Writers);
    else if (type == "arranger" || type == "instrument arranger" || type == "vocal arranger" || type == "orchestrator")
        c.add(name, id, "arranger", G::Writers);
    else if (type == "producer") {
        const char* role = hasAttribute(attrs, "executive") ? "executive producer"
                           : hasAttribute(attrs, "co")      ? "co-producer"
                           : hasAttribute(attrs, "additional") ? "additional producer"
                                                              : "producer";
        c.add(name, id, role, G::Producers);
    } else if (type == "programming" || type == "remixer") c.add(name, id, type, G::Producers);
    else if (type == "engineer") c.add(name, id, hasAttribute(attrs, "assistant") ? "assistant engineer" : "engineer", G::Engineers);
    else if (type == "mix") c.add(name, id, "mixing engineer", G::Engineers);
    else if (type == "mastering") c.add(name, id, "mastering engineer", G::Engineers);
    else if (type == "recording") c.add(name, id, "recording engineer", G::Engineers);
    else if (type == "sound" || type == "audio" || type == "balance") c.add(name, id, type + " engineer", G::Engineers);
    else if (type == "editor") c.add(name, id, "editor", G::Engineers);
    else if (type == "misc" || type.empty()) return;   // "miscellaneous support": too vague to list
    else c.add(name, id, type);
}

// Title comparison key: ASCII lower-cased, letters and digits only (other UTF-8 bytes kept as they are).
std::string titleKey(std::string_view s) {
    std::string out;
    for (char ch : s) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 0x80) out.push_back(ch);
        else if (std::isalnum(u)) out.push_back(static_cast<char>(std::tolower(u)));
    }
    return out;
}

} // namespace

Credits parseRecordingCredits(const json& rec) {
    Credits c;
    c.provider = "musicbrainz";
    for (const auto& a : parseArtistCredit(get(rec, "artist-credit"))) c.add(a.name, a.id, "main artist", CreditGroup::Performers);
    for (const auto& rel : arr(rec, "relations")) {
        const std::string target = str(rel, "target-type");
        if (target == "artist") {
            addArtistRelation(c, rel);
        } else if (target == "work") {
            for (const auto& wr : arr(get(rel, "work"), "relations"))
                if (str(wr, "target-type") == "artist") addArtistRelation(c, wr);
        } else if (target == "label") {
            c.addSource(str(get(rel, "label"), "name"));
        }
    }
    return c;
}

std::string searchableTitle(std::string_view title) {
    std::string s(title);
    // "(feat. X)", "[with X]", "(ft. X)", "(featuring X)".
    for (size_t open = s.find_first_of("(["); open != std::string::npos; open = s.find_first_of("([", open)) {
        const char close = s[open] == '(' ? ')' : ']';
        const size_t end = s.find(close, open + 1);
        if (end == std::string::npos) break;
        const std::string inner = asciiLower(trim(std::string_view(s).substr(open + 1, end - open - 1)));
        if (inner.rfind("feat", 0) == 0 || inner.rfind("ft.", 0) == 0 || inner.rfind("with ", 0) == 0) {
            s.erase(open, end - open + 1);
            continue;
        }
        open = end + 1;
    }
    // " - 2011 Remaster", " - Radio Edit", " - Single Version", " - Mono".
    if (const size_t dash = s.rfind(" - "); dash != std::string::npos) {
        const std::string tail = asciiLower(s.substr(dash + 3));
        for (std::string_view m : {"remaster", "edit", "version", "mono", "stereo"})
            if (tail.find(m) != std::string::npos) {
                s.erase(dash);
                break;
            }
    }
    std::string out = trim(s);
    // Spaces left behind by a removed part.
    for (size_t i = out.find("  "); i != std::string::npos; i = out.find("  ")) out.erase(i, 1);
    return out;
}

std::vector<std::string> rankRecordings(const json& root, std::string_view title, std::string_view artist, int durationMs) {
    const std::string want = titleKey(searchableTitle(title));
    const std::string wantArtist = titleKey(artist);
    if (want.empty()) return {};
    struct Candidate {
        std::string id;
        int tier;          // 0: within 2 s, 1: within 5 s (or no length known), 2: within 10 s
        int64_t releases;  // the song's main recording is on many releases; its duplicates on few
        int64_t diff, score;
    };
    std::vector<Candidate> found;
    for (const auto& r : arr(root, "recordings")) {
        const std::string id = str(r, "id");
        if (id.empty() || titleKey(searchableTitle(str(r, "title"))) != want) continue;
        if (!wantArtist.empty()) {
            const auto credit = parseArtistCredit(get(r, "artist-credit"));
            std::string joined;
            for (const auto& a : credit) joined += titleKey(a.name);
            const bool named = std::any_of(credit.begin(), credit.end(), [&](const ArtistRef& a) { return titleKey(a.name) == wantArtist; });
            if (!named && joined.find(wantArtist) == std::string::npos) continue;
        }
        const int64_t length = num(r, "length");
        const bool known = durationMs > 0 && length > 0;
        const int64_t diff = known ? std::llabs(length - durationMs) : 5000;
        if (known && diff > 10000) continue;
        const int tier = diff <= 2000 ? 0 : diff <= 5000 ? 1 : 2;
        found.push_back({id, tier, static_cast<int64_t>(arr(r, "releases").size()), diff, num(r, "score")});
    }
    std::stable_sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.releases != b.releases) return a.releases > b.releases;
        if (a.diff != b.diff) return a.diff < b.diff;
        return a.score > b.score;
    });
    std::vector<std::string> out;
    for (auto& c : found) out.push_back(std::move(c.id));
    return out;
}

std::string pickRecording(const json& root, std::string_view title, std::string_view artist, int durationMs) {
    auto ranked = rankRecordings(root, title, artist, durationMs);
    return ranked.empty() ? std::string() : std::move(ranked.front());
}

std::unordered_map<std::string, int64_t> parsePopularity(const json& root) {
    std::unordered_map<std::string, int64_t> out;
    const json& list = root.is_array() ? root : arr(root, "payload");
    for (const auto& row : list) {
        const std::string id = str(row, "recording_mbid");
        if (!id.empty()) out[id] = std::max<int64_t>(0, num(row, "total_listen_count"));
    }
    return out;
}

std::vector<Track> rankTopTracks(std::vector<RecordingHit> hits, const std::unordered_map<std::string, int64_t>& listens,
                                 int limit) {
    if (std::any_of(hits.begin(), hits.end(), [](const RecordingHit& h) { return h.official; }))
        std::erase_if(hits, [](const RecordingHit& h) { return !h.official; });

    struct Group {
        RecordingHit* best = nullptr;
        int64_t bestListens = -1;
        int64_t totalListens = 0;
        int releases = 0;
        bool alternate = false;
    };
    std::unordered_map<std::string, Group> groups;
    std::vector<std::string> order;
    for (auto& h : hits) {
        const std::string key = asciiLower(trim(h.track.name));
        const auto it = listens.find(h.track.id);
        const int64_t l = it == listens.end() ? 0 : it->second;
        auto [git, inserted] = groups.try_emplace(key);
        if (inserted) order.push_back(key);
        Group& g = git->second;
        g.totalListens += l;
        g.releases += h.releaseCount;
        const bool better = !g.best || l > g.bestListens ||
                            (l == g.bestListens && (h.releaseCount > g.best->releaseCount ||
                                                    (g.best->track.album.id.empty() && !h.track.album.id.empty())));
        if (better) {
            g.best = &h;
            g.bestListens = l;
        }
        g.alternate = isAlternateVersion(key);
    }
    std::vector<Group*> sorted;
    for (const auto& k : order) sorted.push_back(&groups[k]);
    std::stable_sort(sorted.begin(), sorted.end(), [](const Group* a, const Group* b) {
        if (a->totalListens != b->totalListens) return a->totalListens > b->totalListens;
        if (a->alternate != b->alternate) return !a->alternate;
        return a->releases > b->releases;
    });
    std::vector<Track> out;
    for (Group* g : sorted) {
        if (static_cast<int>(out.size()) >= limit) break;
        Track t = g->best->track;
        t.listenCount = g->totalListens;
        out.push_back(std::move(t));
    }
    return out;
}

// ---- releases ------------------------------------------------------------------------------------------------
std::string pickRepresentativeRelease(const json& rgLookup) {
    const json& releases = arr(rgLookup, "releases");
    if (releases.empty()) return {};
    const bool anyOfficial = std::any_of(releases.begin(), releases.end(),
                                         [](const json& r) { return asciiLower(str(r, "status")) == "official"; });

    auto trackCount = [](const json& r) {
        int64_t n = 0;
        for (const auto& m : arr(r, "media")) n += num(m, "track-count");
        return n;
    };
    int64_t minTracks = -1;
    for (const auto& r : releases) {
        if (anyOfficial && asciiLower(str(r, "status")) != "official") continue;
        const int64_t n = trackCount(r);
        if (n > 0 && (minTracks < 0 || n < minTracks)) minTracks = n;
    }

    const json* best = nullptr;
    double bestScore = -1e18;
    std::string bestDate;
    for (const auto& r : releases) {
        if (str(r, "id").empty()) continue;
        if (anyOfficial && asciiLower(str(r, "status")) != "official") continue;
        double score = 0;
        const std::string country = str(r, "country");
        if (country == "XW") score += 20;
        else if (country == "TR") score += 15;
        int good = 0, bad = 0;
        for (const auto& m : arr(r, "media")) {
            const std::string f = asciiLower(str(m, "format"));
            if (f.find("cd") != std::string::npos || f.find("digital") != std::string::npos) ++good;
            else if (!f.empty()) ++bad;
        }
        if (good && !bad) score += 10;
        else if (bad && !good) score -= 5;
        const int64_t n = trackCount(r);
        if (minTracks > 0 && n > minTracks) score -= 2.0 * static_cast<double>(n - minTracks);
        if (n == 0) score -= 3;
        const std::string date = str(r, "date");
        const bool earlier = !date.empty() && (bestDate.empty() || date < bestDate);
        if (!best || score > bestScore || (score == bestScore && earlier)) {
            best = &r;
            bestScore = score;
            bestDate = date;
        }
    }
    return best ? str(*best, "id") : std::string{};
}

void applyRelease(Album& album, const json& release) {
    album.releaseId = str(release, "id");
    if (album.artists.empty()) album.artists = parseArtistCredit(get(release, "artist-credit"));
    if (album.firstReleaseDate.empty()) album.firstReleaseDate = str(release, "date");
    for (const auto& li : arr(release, "label-info")) {
        const std::string name = str(get(li, "label"), "name");
        if (!name.empty() && name != "[no label]") {
            album.label = name;
            break;
        }
    }
    AlbumRef ref{album.id, album.name, album.images};
    album.tracks.clear();
    for (const auto& medium : arr(release, "media")) {
        const json& tracks = get(medium, "tracks").is_array() ? arr(medium, "tracks") : arr(medium, "track");
        for (const auto& t : tracks) {
            const json& rec = get(t, "recording");
            Track tr;
            tr.id = str(rec, "id");
            if (tr.id.empty()) tr.id = str(t, "id");
            tr.name = str(t, "title");
            if (tr.name.empty()) tr.name = str(rec, "title");
            int64_t len = num(t, "length");
            if (len <= 0) len = num(rec, "length");
            tr.durationMs = static_cast<int>(len);
            tr.trackNumber = static_cast<int>(num(t, "position"));
            tr.artists = parseArtistCredit(get(t, "artist-credit"));
            if (tr.artists.empty()) tr.artists = parseArtistCredit(get(rec, "artist-credit"));
            if (tr.artists.empty()) tr.artists = album.artists;
            tr.album = ref;
            if (!tr.id.empty()) album.tracks.push_back(std::move(tr));
        }
    }
    album.totalTracks = static_cast<int>(album.tracks.size());
}

// ---- ListenBrainz --------------------------------------------------------------------------------------------
std::vector<Image> caaReleaseImages(const std::string& releaseMbid, int64_t caaId) {
    if (releaseMbid.empty()) return {};
    const std::string base = "https://coverartarchive.org/release/" + releaseMbid + "/";
    if (caaId > 0) {
        const std::string id = std::to_string(caaId);
        return {{base + id + "-250.jpg", 250, 250}, {base + id + "-500.jpg", 500, 500},
                {base + id + "-1200.jpg", 1200, 1200}};
    }
    return {{base + "front-250", 250, 250}, {base + "front-500", 500, 500}, {base + "front-1200", 1200, 1200}};
}

std::vector<Artist> parseLbArtists(const json& root, int limit) {
    std::vector<Artist> out;
    std::unordered_set<std::string> seen;
    for (const auto& row : lbPayloadList(root, "artists")) {
        if (static_cast<int>(out.size()) >= limit) break;
        Artist a;
        a.id = str(row, "artist_mbid");
        if (a.id.empty()) {
            const auto ids = strArray(get(row, "artist_mbids"));
            if (!ids.empty()) a.id = ids.front();
        }
        a.name = str(row, "artist_name");
        a.listenCount = num(row, "listen_count");
        if (a.id.empty() || a.name.empty() || !seen.insert(a.id).second) continue;
        out.push_back(std::move(a));
    }
    return out;
}

std::vector<Album> parseLbReleaseGroups(const json& root, int limit) {
    std::vector<Album> out;
    std::unordered_set<std::string> seen;
    for (const auto& row : lbPayloadList(root, "release_groups")) {
        if (static_cast<int>(out.size()) >= limit) break;
        Album a;
        a.id = str(row, "release_group_mbid");
        if (a.id.empty() || !seen.insert(a.id).second) continue;
        a.name = str(row, "release_group_name");
        a.releaseId = str(row, "caa_release_mbid");
        a.artists = lbArtists(row, "artist_name");
        a.images = coverArt(a.id);
        out.push_back(std::move(a));
    }
    return out;
}

std::vector<Track> parseLbRecordings(const json& root, int limit) {
    std::vector<Track> out;
    std::unordered_set<std::string> seen;
    for (const auto& row : lbPayloadList(root, "recordings")) {
        if (static_cast<int>(out.size()) >= limit) break;
        Track t;
        t.id = str(row, "recording_mbid");
        if (t.id.empty() || !seen.insert(t.id).second) continue;
        t.name = str(row, "track_name");
        if (t.name.empty()) t.name = str(row, "recording_name");
        t.artists = lbArtists(row, "artist_name");
        t.durationMs = static_cast<int>(num(row, "length"));
        t.listenCount = num(row, "listen_count", num(row, "total_listen_count"));
        t.album.id = str(row, "release_group_mbid");
        t.album.name = str(row, "release_group_name");
        if (t.album.name.empty()) t.album.name = str(row, "release_name");
        if (!t.album.id.empty()) t.album.images = coverArt(t.album.id);
        else t.album.images = caaReleaseImages(str(row, "caa_release_mbid"), num(row, "caa_id"));
        if (t.album.images.empty() && !str(row, "release_mbid").empty() && num(row, "caa_id") > 0)
            t.album.images = caaReleaseImages(str(row, "release_mbid"), 0);
        out.push_back(std::move(t));
    }
    return out;
}

std::vector<Album> parseFreshReleases(const json& root, int limit) {
    struct Row {
        Album album;
        bool cover;
        bool longForm;
        int64_t listens;
    };
    std::vector<Row> rows;
    std::unordered_set<std::string> seen;
    for (const auto& r : lbPayloadList(root, "releases")) {
        Album a;
        a.id = str(r, "release_group_mbid");
        if (a.id.empty() || !seen.insert(a.id).second) continue;
        a.releaseId = str(r, "release_mbid");
        a.name = str(r, "release_name");
        a.primaryType = str(r, "release_group_primary_type");
        if (auto s = str(r, "release_group_secondary_type"); !s.empty()) a.secondaryTypes.push_back(s);
        a.artists = lbArtists(r, "artist_credit_name");
        a.firstReleaseDate = str(r, "release_date");
        const bool cover = num(r, "caa_id") > 0;
        if (cover) a.images = coverArt(a.id);
        const std::string pt = asciiLower(a.primaryType);
        rows.push_back({std::move(a), cover, pt == "album" || pt == "ep", num(r, "listen_count")});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) {
        if (x.listens != y.listens) return x.listens > y.listens;
        if (x.cover != y.cover) return x.cover;
        if (x.longForm != y.longForm) return x.longForm;
        return x.album.firstReleaseDate > y.album.firstReleaseDate;
    });
    std::vector<Album> out;
    for (auto& r : rows) {
        if (static_cast<int>(out.size()) >= limit) break;
        out.push_back(std::move(r.album));
    }
    return out;
}

// ---- Song relations ----------------------------------------------------------------------------------------------

namespace {

RelatedRecording relatedRecording(const json& rec) {
    RelatedRecording r;
    r.id = str(rec, "id");
    r.title = str(rec, "title");
    r.durationMs = static_cast<int>(num(rec, "length"));
    const auto credit = parseArtistCredit(get(rec, "artist-credit"));
    for (const auto& c : arr(rec, "artist-credit")) r.artist += str(c, "name") + str(c, "joinphrase");
    if (!credit.empty()) r.mainArtist = credit[0].name;
    if (r.artist.empty()) r.artist = r.mainArtist;
    return r;
}

// Folded "title|artist" (ASCII case only: enough to drop MusicBrainz' duplicate recordings of one version).
std::string relatedKey(const RelatedRecording& r) { return asciiLower(r.title) + "|" + asciiLower(r.mainArtist); }

bool hasAttribute(const json& rel, std::string_view name) {
    for (const auto& a : arr(rel, "attributes"))
        if (a.is_string() && a.get<std::string>() == name) return true;
    return false;
}

} // namespace

RecordingRelations parseRecordingRelations(const json& recording) {
    RecordingRelations out;
    const auto credit = parseArtistCredit(get(recording, "artist-credit"));
    if (!credit.empty()) out.artist = credit[0].name;
    std::unordered_set<std::string> seen;
    for (const auto& rel : arr(recording, "relations")) {
        const std::string type = str(rel, "type");
        const bool forward = str(rel, "direction") != "backward";
        if (type == "performance" && str(rel, "target-type") == "work") {
            if (const std::string id = str(get(rel, "work"), "id"); !id.empty()) out.workIds.push_back(id);
            if (hasAttribute(rel, "cover")) out.cover = true;
            continue;
        }
        if (str(rel, "target-type") != "recording") continue;
        std::vector<RelatedRecording>* list = nullptr;
        if (type == "samples material") list = forward ? &out.samples : &out.sampledIn;
        else if (type == "remix") list = forward ? &out.remixOf : &out.remixedBy;
        if (!list) continue;
        RelatedRecording r = relatedRecording(get(rel, "recording"));
        if (r.id.empty() || r.title.empty()) continue;
        if (!seen.insert(type + (forward ? ">" : "<") + relatedKey(r)).second) continue;
        list->push_back(std::move(r));
    }
    return out;
}

WorkRecordings parseWorkRecordings(const json& work, const std::string& exceptArtist, size_t max) {
    WorkRecordings out;
    std::unordered_set<std::string> coverArtists, originalArtists;
    const std::string except = asciiLower(exceptArtist);
    for (const auto& rel : arr(work, "relations")) {
        if (str(rel, "type") != "performance" || str(rel, "target-type") != "recording") continue;
        RelatedRecording r = relatedRecording(get(rel, "recording"));
        if (r.id.empty() || r.title.empty() || r.mainArtist.empty()) continue;
        const std::string artist = asciiLower(r.mainArtist);
        if (hasAttribute(rel, "cover")) {
            if (hasAttribute(rel, "medley") || hasAttribute(rel, "partial") || artist == except) continue;
            if (out.covers.size() < max && coverArtists.insert(artist).second) out.covers.push_back(std::move(r));
        } else if (!hasAttribute(rel, "live") && !hasAttribute(rel, "medley") && !hasAttribute(rel, "partial")) {
            if (out.originals.size() < max && originalArtists.insert(artist).second) out.originals.push_back(std::move(r));
        }
    }
    return out;
}

std::string spotifyArtistId(const json& artistLookup) {
    constexpr std::string_view kPrefix = "open.spotify.com/artist/";
    for (const auto& rel : arr(artistLookup, "relations")) {
        const std::string url = str(get(rel, "url"), "resource");
        const auto p = url.find(kPrefix);
        if (p == std::string::npos) continue;
        std::string id = url.substr(p + kPrefix.size());
        if (const auto end = id.find_first_of("/?#"); end != std::string::npos) id.resize(end);
        if (id.size() == 22 && std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }))
            return "spotify:artist:" + id;
    }
    return {};
}

// ---- Countries ---------------------------------------------------------------------------------------------------

namespace {
// "gb" / "GB" -> "GB"; "" unless two ASCII letters.
std::string countryCode(std::string_view s) {
    if (s.size() != 2 || !std::isalpha(static_cast<unsigned char>(s[0])) || !std::isalpha(static_cast<unsigned char>(s[1]))) return {};
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}
} // namespace

std::string areaCountryCode(const json& area) {
    for (const auto& code : strArray(get(area, "iso-3166-1-codes")))
        if (auto c = countryCode(code); !c.empty()) return c;
    // "GB-ENG", "TR-25", "US-CA": the country, then '-' and the subdivision.
    for (const auto& code : strArray(get(area, "iso-3166-2-codes")))
        if (code.size() > 3 && code[2] == '-')
            if (auto c = countryCode(std::string_view(code).substr(0, 2)); !c.empty()) return c;
    return {};
}

const json& parentArea(const json& areaLookup) {
    for (const auto& rel : arr(areaLookup, "relations"))
        if (str(rel, "type") == "part of" && str(rel, "direction") == "backward" && get(rel, "area").is_object())
            return get(rel, "area");
    return nullJson();
}

std::string artistCountryCode(const json& artist) {
    if (auto c = countryCode(str(artist, "country")); !c.empty()) return c;
    return areaCountryCode(get(artist, "area"));
}

const json& pickArtistHit(const json& root, const std::string& name) {
    const std::wstring want = foldForSearch(toWide(name));
    if (want.empty()) return nullJson();
    const json* best = nullptr;
    const json* lone = nullptr;
    int64_t bestVotes = 0;
    int exact = 0;
    for (const auto& a : arr(root, "artists")) {
        if (num(a, "score") < 90 || foldForSearch(toWide(str(a, "name"))) != want || str(a, "id").empty()) continue;
        ++exact;
        lone = &a;
        int64_t votes = 0;
        for (const auto& t : arr(a, "tags")) votes += std::max<int64_t>(0, num(t, "count"));
        if (votes > bestVotes) {
            bestVotes = votes;
            best = &a;
        }
    }
    if (best) return *best;
    return exact == 1 ? *lone : nullJson();
}

std::string resolveAreaCountry(const json& area, const std::function<std::optional<json>(const std::string&)>& lookupArea,
                               int maxSteps) {
    if (auto c = areaCountryCode(area); !c.empty()) return c;
    std::string id = str(area, "id");
    std::unordered_set<std::string> seen;
    for (int step = 0; step < maxSteps && !id.empty() && seen.insert(id).second; ++step) {
        const std::optional<json> lookup = lookupArea ? lookupArea(id) : std::nullopt;
        if (!lookup) return {};
        if (auto c = areaCountryCode(*lookup); !c.empty()) return c;   // the area itself (a search hit had no codes)
        const json& up = parentArea(*lookup);
        if (auto c = areaCountryCode(up); !c.empty()) return c;
        id = str(up, "id");
    }
    return {};
}

std::vector<ArtistRef> rankCountryArtists(const json& root, const std::string& country, size_t limit) {
    std::vector<std::pair<int64_t, ArtistRef>> hits;
    for (const auto& a : arr(root, "artists")) {
        const std::string c = countryCode(str(a, "country"));
        if (str(a, "id").empty() || str(a, "name").empty() || c.empty() || c != country) continue;
        int64_t votes = 0;
        for (const auto& t : arr(a, "tags")) votes += std::max<int64_t>(0, num(t, "count"));
        if (votes > 0) hits.push_back({votes, {str(a, "id"), str(a, "name")}});
    }
    std::stable_sort(hits.begin(), hits.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    std::vector<ArtistRef> out;
    for (size_t i = 0; i < hits.size() && out.size() < limit; ++i) out.push_back(std::move(hits[i].second));
    return out;
}

std::vector<Artist> parseSimilarArtists(const json& root, const std::string& selfId, int limit) {
    // Labs returns a flat array; older deployments wrapped it as [{ "data": [...] }, ...].
    const json* list = &root;
    if (root.is_array() && !root.empty() && get(root[0], "data").is_array()) list = &get(root[0], "data");
    if (!list->is_array()) list = &lbPayloadList(root, "artists");
    std::vector<std::pair<int64_t, Artist>> rows;
    std::unordered_set<std::string> seen;
    for (const auto& row : *list) {
        Artist a;
        a.id = str(row, "artist_mbid");
        a.name = str(row, "name");
        if (a.name.empty()) a.name = str(row, "artist_name");
        a.type = str(row, "type");
        a.disambiguation = str(row, "comment");
        if (a.id.empty() || a.name.empty() || a.id == selfId || !seen.insert(a.id).second) continue;
        rows.emplace_back(num(row, "score"), std::move(a));
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    std::vector<Artist> out;
    for (auto& [s, a] : rows) {
        if (static_cast<int>(out.size()) >= limit) break;
        out.push_back(std::move(a));
    }
    return out;
}

} // namespace st::mb::detail
