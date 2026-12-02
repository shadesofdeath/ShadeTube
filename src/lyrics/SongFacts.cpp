#include "lyrics/SongFacts.h"

#include "core/Http.h"
#include "core/Log.h"
#include "lyrics/Lyrics.h"

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>

namespace st::lyrics {

using json = nlohmann::json;

namespace {

struct RelationInfo {
    Relation relation;
    const char* name;
};
constexpr RelationInfo kRelations[kRelationCount] = {
    {Relation::Samples, "samples"},           {Relation::SampledIn, "sampled_in"},
    {Relation::Interpolates, "interpolates"}, {Relation::InterpolatedBy, "interpolated_by"},
    {Relation::CoverOf, "cover_of"},          {Relation::CoveredBy, "covered_by"},
    {Relation::RemixOf, "remix_of"},          {Relation::RemixedBy, "remixed_by"},
    {Relation::LiveVersionOf, "live_version_of"}, {Relation::PerformedLiveAs, "performed_live_as"},
};

std::string jstr(const json& j, const char* key) {
    if (!j.is_object()) return {};
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// Genius puts non-breaking spaces in names ("by Daft Punk"): plain spaces, trimmed.
std::string clean(std::string s) {
    for (size_t p; (p = s.find("\xC2\xA0")) != std::string::npos;) s.replace(p, 2, " ");
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

// Genius' own translation / romanization pages ("Genius Türkçe Çeviriler", "Genius English Translations").
bool geniusOwn(const std::string& artist) { return artist.rfind("Genius ", 0) == 0 || artist == "Genius"; }

std::string mainArtistOf(const json& song) {
    if (const auto pa = song.find("primary_artist"); pa != song.end() && pa->is_object())
        if (std::string n = clean(jstr(*pa, "name")); !n.empty()) return n;
    std::string names = clean(jstr(song, "primary_artist_names"));
    if (names.empty()) names = clean(jstr(song, "artist_names"));
    for (const char* sep : {" & ", ", "})
        if (const auto p = names.find(sep); p != std::string::npos) names.resize(p);
    return names;
}

// The description as plain text: Genius' "?" (no description yet) is none, a line that is only a link (an embedded
// video) goes, runs of blank lines become one paragraph break.
std::string descriptionText(const std::string& raw) {
    std::string out;
    size_t start = 0;
    bool blank = false;
    while (start <= raw.size()) {
        size_t end = raw.find('\n', start);
        if (end == std::string::npos) end = raw.size();
        const std::string line = clean(raw.substr(start, end - start));
        start = end + 1;
        const bool link = (line.rfind("http://", 0) == 0 || line.rfind("https://", 0) == 0) && line.find(' ') == std::string::npos;
        if (line.empty() || link) {
            blank = !out.empty();
        } else {
            if (!out.empty()) out += blank ? "\n" : " ";
            out += line;
            blank = false;
        }
        if (end == raw.size()) break;
    }
    return out == "?" ? std::string() : out;
}

RelatedSong relatedFrom(const json& s) {
    RelatedSong r;
    r.title = clean(jstr(s, "title"));
    r.artist = clean(jstr(s, "primary_artist_names"));
    if (r.artist.empty()) r.artist = clean(jstr(s, "artist_names"));
    r.mainArtist = mainArtistOf(s);
    if (r.artist.empty()) r.artist = r.mainArtist;
    r.imageUrl = jstr(s, "song_art_image_thumbnail_url");
    if (r.imageUrl.empty()) r.imageUrl = jstr(s, "header_image_thumbnail_url");
    if (r.imageUrl.find("default_cover") != std::string::npos) r.imageUrl.clear();   // Genius' placeholder
    if (const auto d = s.find("release_date_components"); d != s.end() && d->is_object())
        if (const auto y = d->find("year"); y != d->end() && y->is_number_integer()) r.year = y->get<int>();
    r.url = jstr(s, "url");
    return r;
}

} // namespace

bool relationFromName(const std::string& name, Relation& out) {
    for (const auto& r : kRelations)
        if (name == r.name) {
            out = r.relation;
            return true;
        }
    return false;
}

const char* relationName(Relation r) {
    for (const auto& x : kRelations)
        if (x.relation == r) return x.name;
    return "";
}

int64_t pickGeniusSong(const std::string& searchBody, const std::string& title, const std::vector<std::string>& artists) {
    const json j = json::parse(searchBody, nullptr, false);
    if (!j.is_object()) return 0;
    const json* sections = nullptr;
    if (const auto r = j.find("response"); r != j.end() && r->is_object())
        if (const auto s = r->find("sections"); s != r->end() && s->is_array()) sections = &*s;
    if (!sections) return 0;
    for (const auto& sec : *sections) {
        const auto hits = sec.find("hits");
        if (hits == sec.end() || !hits->is_array()) continue;
        for (const auto& h : *hits) {
            const auto res = h.find("result");
            if (res == h.end() || !res->is_object() || jstr(*res, "_type") != "song") continue;
            const std::string main = mainArtistOf(*res);
            if (geniusOwn(main)) continue;
            const std::string hitTitle = clean(jstr(*res, "title"));
            // The song's own title against Genius' (its "(feat. X)" / " - Remastered" parts fold away), by one of
            // the track's artists.
            if (sameSong(title, artists, hitTitle, main) || sameSong(hitTitle, {main}, title, artists.empty() ? std::string() : artists[0])) {
                if (const auto id = res->find("id"); id != res->end() && id->is_number_integer()) return id->get<int64_t>();
            }
        }
    }
    return 0;
}

std::optional<SongFacts> parseGeniusSong(const std::string& body) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object()) return std::nullopt;
    const auto resp = j.find("response");
    if (resp == j.end() || !resp->is_object()) return std::nullopt;
    const auto song = resp->find("song");
    if (song == resp->end() || !song->is_object()) return std::nullopt;
    SongFacts f;
    f.source = kSourceGenius;
    f.title = clean(jstr(*song, "title"));
    f.artist = clean(jstr(*song, "primary_artist_names"));
    if (f.artist.empty()) f.artist = clean(jstr(*song, "artist_names"));
    f.url = jstr(*song, "url");
    if (const auto d = song->find("description"); d != song->end()) {
        if (d->is_object()) f.description = descriptionText(jstr(*d, "plain"));
        else if (d->is_string()) f.description = descriptionText(d->get<std::string>());
    }
    std::vector<RelationGroup> groups;
    if (const auto rels = song->find("song_relationships"); rels != song->end() && rels->is_array()) {
        for (const auto& rel : *rels) {
            Relation kind;
            std::string type = jstr(rel, "relationship_type");
            if (type.empty()) type = jstr(rel, "type");
            if (!relationFromName(type, kind)) continue;
            const auto songs = rel.find("songs");
            if (songs == rel.end() || !songs->is_array()) continue;
            RelationGroup g{kind, {}};
            std::set<std::string> seen;
            for (const auto& s : *songs) {
                if (!s.is_object()) continue;
                RelatedSong r = relatedFrom(s);
                if (r.title.empty() || r.mainArtist.empty() || geniusOwn(r.mainArtist)) continue;
                if (!seen.insert(foldTitle(r.title) + "|" + foldTitle(r.mainArtist, false)).second) continue;
                g.songs.push_back(std::move(r));
                if (g.songs.size() >= kMaxPerRelation) break;
            }
            if (g.songs.empty()) continue;
            if (auto same = std::find_if(groups.begin(), groups.end(), [&](const RelationGroup& x) { return x.relation == kind; });
                same != groups.end())
                continue;
            groups.push_back(std::move(g));
        }
    }
    std::sort(groups.begin(), groups.end(),
              [](const RelationGroup& a, const RelationGroup& b) { return static_cast<int>(a.relation) < static_cast<int>(b.relation); });
    f.relations = std::move(groups);
    return f;
}

std::optional<SongFacts> geniusSongFacts(const std::string& title, const std::vector<std::string>& artists,
                                         const YoutubeExplode::CancellationToken& ct, const SearchTransport& transport) {
    if (title.find_first_not_of(" \t") == std::string::npos) return SongFacts{kSourceGenius, {}, {}, {}, {}, {}};
    auto get = [&](const std::string& url) {
        return transport ? transport(url, ct) : http::get(url, {{"User-Agent", userAgent()}, {"Accept", "application/json"}}, ct);
    };
    // The search: the song's title without its version parts, and its first artist.
    std::string q = title;
    if (const auto br = q.find(" ("); br != std::string::npos && br > 0) q.resize(br);
    if (const auto dash = q.find(" - "); dash != std::string::npos && dash > 0) q.resize(dash);
    if (!artists.empty() && !artists[0].empty()) q = artists[0] + " " + q;
    try {
        const auto search = get("https://genius.com/api/search/song?q=" + http::urlEncode(q) + "&per_page=10");
        if (search.statusCode != 200) {
            ST_LOG_WARN("lyrics", "genius song search HTTP {}", search.statusCode);
            return std::nullopt;
        }
        const json sj = json::parse(search.body, nullptr, false);
        if (!sj.is_object() || !sj.contains("response")) {   // a bot check page instead of the API
            ST_LOG_WARN("lyrics", "genius song search: not the API's answer");
            return std::nullopt;
        }
        const int64_t id = pickGeniusSong(search.body, title, artists);
        if (id <= 0) return SongFacts{kSourceGenius, {}, {}, {}, {}, {}};
        const auto song = get("https://genius.com/api/songs/" + std::to_string(id) + "?text_format=plain");
        if (song.statusCode != 200) {
            ST_LOG_WARN("lyrics", "genius song {} HTTP {}", id, song.statusCode);
            return std::nullopt;
        }
        auto facts = parseGeniusSong(song.body);
        if (!facts) ST_LOG_WARN("lyrics", "genius song {}: not the API's answer", id);
        return facts;
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
        ST_LOG_WARN("lyrics", "genius song lookup failed: {}", e.what());
        return std::nullopt;
    }
}

} // namespace st::lyrics
