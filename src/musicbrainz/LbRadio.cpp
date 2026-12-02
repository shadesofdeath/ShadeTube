// ListenBrainz LB Radio: prompts, the answers' parsing and the requests (see LbRadio.h).
#include "musicbrainz/LbRadio.h"

#include "core/Http.h"
#include "core/Log.h"
#include "musicbrainz/MusicBrainz.h"
#include "musicbrainz/Net.h"
#include "musicbrainz/Parse.h"

#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

namespace st::mb::lbradio {

namespace {

using detail::arr;
using detail::get;
using detail::num;
using detail::str;

constexpr const char* kApi = "https://api.listenbrainz.org/1";
constexpr std::chrono::seconds kRadioTtl{30 * 60};   // the radio blocks are random per call: a short cache only
constexpr int kMetadataBatch = 50;

// "https://musicbrainz.org/recording/<mbid>" -> "<mbid>"; a bare MBID stays.
std::string mbidOf(const std::string& s) {
    const size_t slash = s.find_last_of('/');
    std::string id = slash == std::string::npos ? s : s.substr(slash + 1);
    return id.size() == 36 ? id : std::string{};
}

int yearOf(const std::string& date) {   // "1997-10-27" / "1997"
    if (date.size() < 4) return 0;
    int y = 0;
    for (int i = 0; i < 4; ++i) {
        if (date[i] < '0' || date[i] > '9') return 0;
        y = y * 10 + (date[i] - '0');
    }
    return y;
}

json fetchLb(const std::string& url, std::chrono::seconds ttl, const CT& ct, const std::string& token = {}) {
    net::Request r;
    r.service = net::Service::ListenBrainz;
    r.url = url;
    r.ttl = ttl;
    r.token = token;
    r.store = ttl.count() > 0;
    auto j = net::fetch(r, ct);
    return j ? std::move(*j) : json();
}

} // namespace

const char* modeName(Mode m) {
    switch (m) {
    case Mode::Easy: return "easy";
    case Mode::Medium: return "medium";
    case Mode::Hard: return "hard";
    }
    return "medium";
}

Mode modeFor(double discovery) {
    if (discovery < 0.34) return Mode::Easy;
    if (discovery < 0.67) return Mode::Medium;
    return Mode::Hard;
}

PopRange popularity(Mode m) {
    switch (m) {
    case Mode::Easy: return {60, 100};
    case Mode::Medium: return {30, 80};
    case Mode::Hard: return {0, 50};
    }
    return {};
}

// ---- prompts ------------------------------------------------------------------------------------------------------

std::string prompt(const std::vector<PromptTerm>& terms) {
    auto clean = [](std::string s) {
        std::erase_if(s, [](char c) { return c == '(' || c == ')' || c == ':' || c == ','; });
        while (!s.empty() && s.back() == ' ') s.pop_back();
        while (!s.empty() && s.front() == ' ') s.erase(s.begin());
        return s;
    };
    std::string out, tags;
    for (const auto& t : terms) {
        const std::string v = clean(t.value);
        if (v.empty()) continue;
        if (t.kind == PromptTerm::Kind::Artist) {
            if (!out.empty()) out += ' ';
            out += "artist:(" + v + ")";
        } else {
            if (!tags.empty()) tags += ',';
            tags += v;
        }
    }
    if (!tags.empty()) {
        if (!out.empty()) out += ' ';
        out += "tag:(" + tags + ")::or";
    }
    return out;
}

// ---- parsing ------------------------------------------------------------------------------------------------------

std::vector<Recording> parseJspf(const json& root) {
    const json* pl = &root;
    if (const json& payload = get(root, "payload"); payload.is_object()) pl = &get(get(payload, "jspf"), "playlist");
    else if (const json& p = get(root, "playlist"); p.is_object()) pl = &p;
    std::vector<Recording> out;
    std::unordered_set<std::string> seen;
    for (const auto& t : arr(*pl, "track")) {
        if (!t.is_object()) continue;
        Recording r;
        const json& ident = get(t, "identifier");
        if (ident.is_string()) r.mbid = mbidOf(ident.get<std::string>());
        else if (ident.is_array())
            for (const auto& i : ident)
                if (i.is_string() && r.mbid.empty()) r.mbid = mbidOf(i.get<std::string>());
        if (r.mbid.empty() || !seen.insert(r.mbid).second) continue;
        r.title = str(t, "title");
        r.durationMs = static_cast<int>(std::max<int64_t>(0, num(t, "duration")));
        r.releaseName = str(t, "album");
        const json& ext = get(get(t, "extension"), "https://musicbrainz.org/doc/jspf#track");
        const json& meta = get(ext, "additional_metadata");
        for (const auto& a : arr(meta, "artists"))
            if (a.is_object()) {
                const std::string name = str(a, "artist_credit_name");
                if (!name.empty()) r.artists.push_back({str(a, "artist_mbid"), name});
            }
        if (r.artists.empty()) {
            const std::string creator = str(t, "creator");
            std::string id;
            for (const auto& u : arr(ext, "artist_identifiers"))
                if (u.is_string() && id.empty()) id = mbidOf(u.get<std::string>());
            if (!creator.empty()) r.artists.push_back({id, creator});
        }
        r.images = detail::caaReleaseImages(str(meta, "caa_release_mbid"), num(meta, "caa_id"));
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<Recording> parseTagRecordings(const json& root) {
    std::vector<Recording> out;
    if (!root.is_array()) return out;
    std::unordered_set<std::string> seen;
    for (const auto& row : root) {
        const std::string id = mbidOf(str(row, "recording_mbid"));
        if (id.empty() || !seen.insert(id).second) continue;
        Recording r;
        r.mbid = id;
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<Recording> parseArtistRadio(const json& root) {
    std::vector<Recording> out;
    if (!root.is_object()) return out;
    // Per artist, in the answer's order; then one of each artist in turn.
    std::vector<std::vector<Recording>> perArtist;
    std::unordered_map<std::string, size_t> artistIndex;
    std::unordered_set<std::string> seen;
    for (const auto& [seed, rows] : root.items()) {
        if (!rows.is_array()) continue;
        for (const auto& row : rows) {
            const std::string id = mbidOf(str(row, "recording_mbid"));
            if (id.empty() || !seen.insert(id).second) continue;
            Recording r;
            r.mbid = id;
            const std::string artistId = str(row, "similar_artist_mbid");
            const std::string name = str(row, "similar_artist_name");
            if (!name.empty()) r.artists.push_back({artistId, name});
            r.listens = num(row, "total_listen_count");
            const std::string key = artistId.empty() ? name : artistId;
            auto [it, fresh] = artistIndex.try_emplace(key, perArtist.size());
            if (fresh) perArtist.emplace_back();
            perArtist[it->second].push_back(std::move(r));
        }
    }
    for (size_t round = 0;; ++round) {
        bool any = false;
        for (auto& list : perArtist)
            if (round < list.size()) {
                out.push_back(std::move(list[round]));
                any = true;
            }
        if (!any) break;
    }
    return out;
}

void applyMetadata(std::vector<Recording>& recordings, const json& root) {
    if (!root.is_object()) return;
    for (auto& r : recordings) {
        const auto it = root.find(r.mbid);
        if (it == root.end() || !it->is_object()) continue;
        const json& m = *it;
        const json& rec = get(m, "recording");
        if (const std::string name = str(rec, "name"); !name.empty()) r.title = name;
        if (const int64_t len = num(rec, "length"); len > 0) r.durationMs = static_cast<int>(len);
        r.isrcs.clear();
        for (const auto& i : arr(rec, "isrcs"))
            if (i.is_string()) r.isrcs.push_back(i.get<std::string>());
        std::vector<catalog::ArtistRef> artists;
        for (const auto& a : arr(get(m, "artist"), "artists"))
            if (a.is_object() && !str(a, "name").empty()) artists.push_back({str(a, "artist_mbid"), str(a, "name")});
        if (artists.empty())
            if (const std::string credit = str(get(m, "artist"), "name"); !credit.empty()) artists.push_back({"", credit});
        if (!artists.empty()) r.artists = std::move(artists);
        const json& rel = get(m, "release");
        if (const std::string rg = str(rel, "release_group_mbid"); !rg.empty()) r.releaseGroupMbid = rg;
        if (const std::string name = str(rel, "name"); !name.empty()) r.releaseName = name;
        int year = static_cast<int>(num(rel, "year"));
        if (year <= 0) year = yearOf(str(rec, "first_release_date"));
        if (year > 0) r.year = year;
        const std::string caaRelease = str(rel, "caa_release_mbid");
        if (!caaRelease.empty()) r.images = detail::caaReleaseImages(caaRelease, num(rel, "caa_id"));
    }
}

catalog::Track toTrack(const Recording& r) {
    catalog::Track t;
    t.id = r.mbid;
    t.name = r.title;
    t.artists = r.artists;
    t.durationMs = r.durationMs;
    t.album.id = r.releaseGroupMbid;
    t.album.name = r.releaseName;
    t.album.images = r.images;
    return t;
}

// ---- network ------------------------------------------------------------------------------------------------------

std::vector<Recording> explore(const std::string& promptText, Mode mode, const std::string& token, const CT& ct) {
    const std::string url = std::string(kApi) + "/explore/lb-radio?prompt=" + http::urlEncode(promptText) +
                            "&mode=" + modeName(mode);
    // Never cached: the answer is random per call and made for this user.
    const json j = fetchLb(url, std::chrono::seconds{0}, ct, token);
    return parseJspf(j);
}

std::vector<Recording> artistRadio(const std::string& artistMbid, Mode mode, int maxSimilarArtists, int perArtist,
                                   bool fresh, const CT& ct) {
    const PopRange pop = popularity(mode);
    const std::string url = std::string(kApi) + "/lb-radio/artist/" + http::urlEncode(artistMbid) +
                            "?mode=" + modeName(mode) + "&max_similar_artists=" + std::to_string(maxSimilarArtists) +
                            "&max_recordings_per_artist=" + std::to_string(perArtist) +
                            "&pop_begin=" + std::to_string(pop.begin) + "&pop_end=" + std::to_string(pop.end);
    return parseArtistRadio(fetchLb(url, fresh ? std::chrono::seconds{0} : kRadioTtl, ct));
}

std::vector<Recording> tagRadio(const std::vector<std::string>& tags, Mode mode, bool all, int count, bool fresh,
                                const CT& ct) {
    if (tags.empty()) return {};
    const PopRange pop = popularity(mode);
    std::string url = std::string(kApi) + "/lb-radio/tags?";
    for (const auto& t : tags) url += "tag=" + http::urlEncode(t) + "&";
    url += std::string("operator=") + (all ? "and" : "or") + "&pop_begin=" + std::to_string(pop.begin) +
           "&pop_end=" + std::to_string(pop.end) + "&count=" + std::to_string(count);
    return parseTagRecordings(fetchLb(url, fresh ? std::chrono::seconds{0} : kRadioTtl, ct));
}

void recordingMetadata(std::vector<Recording>& recordings, bool years, const CT& ct) {
    std::vector<std::string> ids;
    for (const auto& r : recordings)
        if ((r.title.empty() || (years && r.year <= 0)) && !r.mbid.empty()) ids.push_back(r.mbid);
    for (size_t i = 0; i < ids.size(); i += kMetadataBatch) {
        std::string list;
        for (size_t k = i; k < std::min(ids.size(), i + kMetadataBatch); ++k) list += (list.empty() ? "" : ",") + ids[k];
        const std::string url = std::string(kApi) + "/metadata/recording/?recording_mbids=" + list + "&inc=artist%20release";
        applyMetadata(recordings, fetchLb(url, net::ttl::lookup, ct));
    }
}

} // namespace st::mb::lbradio
