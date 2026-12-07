#include "spotify/SpotifyApi.h"

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "spotify/Auth.h" // kUserAgent
#include "spotify/HashRegistry.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <map>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace st::spotify {
namespace {

using json = nlohmann::json;

constexpr const char* kEndpoint = "https://api-partner.spotify.com/pathfinder/v2/query";
// The web player's playlist service (create / rename / rootlist edits). Same Bearer token as Pathfinder.
constexpr const char* kPlaylistService = "https://spclient.wg.spotify.com/playlist/v2";

// Persisted-query hashes (per operation name) come from spotify/HashRegistry: a built-in table plus hashes learned
// from the live web player when Spotify retires one (self-healing, see query()).

// ---- small JSON helpers (never throw on unexpected shapes) --------------------------------------------------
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
int integer(const json& j, const char* key, int def = 0) {
    const json& v = at(j, key);
    return v.is_number_integer() ? v.get<int>() : def;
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

std::vector<ArtistRef> artistRefsFrom(const json& artists) {
    std::vector<ArtistRef> out;
    const json* items = nullptr;
    if (artists.is_object() && at(artists, "items").is_array()) items = &at(artists, "items");
    else if (artists.is_array()) items = &artists;
    if (!items) return out;
    for (const auto& a : *items) {
        const json& d = at(a, "data").is_object() ? at(a, "data") : a;
        ArtistRef r;
        r.id = str(d, "uri");
        r.name = str(at(d, "profile"), "name");
        if (r.name.empty()) r.name = str(d, "name");
        if (!r.name.empty()) out.push_back(std::move(r));
    }
    return out;
}

std::string dateFrom(const json& date) {
    if (!date.is_object()) return {};
    const std::string iso = str(date, "isoString");
    if (iso.size() >= 10) return iso.substr(0, 10);
    if (at(date, "year").is_number()) return std::to_string(at(date, "year").get<int>());
    return {};
}

Track trackFrom(const json& d, const AlbumRef* albumCtx = nullptr) {
    Track t;
    t.id = str(d, "uri");
    t.name = str(d, "name");
    if (at(d, "trackDuration").is_object()) t.durationMs = integer(at(d, "trackDuration"), "totalMilliseconds");
    else if (at(d, "duration").is_object()) t.durationMs = integer(at(d, "duration"), "totalMilliseconds");
    t.trackNumber = integer(d, "trackNumber");
    if (at(d, "playability").is_object()) {
        const json& p = at(at(d, "playability"), "playable");
        t.playable = p.is_boolean() ? p.get<bool>() : true;
    }
    t.explicitContent = str(at(d, "contentRating"), "label") == "EXPLICIT";
    if (at(d, "playcount").is_string()) {
        try {
            t.listenCount = std::stoll(at(d, "playcount").get<std::string>());
        } catch (...) {
        }
    }
    t.artists = artistRefsFrom(at(d, "artists"));
    if (at(d, "albumOfTrack").is_object()) {
        const json& a = at(d, "albumOfTrack");
        t.album.id = str(a, "uri");
        t.album.name = str(a, "name");
        t.album.images = imagesFrom(at(at(a, "coverArt"), "sources"));
        if (t.artists.empty()) t.artists = artistRefsFrom(at(a, "artists"));
    } else if (albumCtx) {
        t.album = *albumCtx;
    }
    return t;
}

// ownerV2.data {username, name} + currentUserCapabilities.canEditItems (libraryV3 items and fetchPlaylist).
// `me` = the logged-in username (may be empty before me() ran: then nothing counts as owned).
void ownershipFrom(const json& d, const std::string& me, Playlist& p) {
    const json& owner = at(at(d, "ownerV2"), "data");
    p.ownerId = str(owner, "username");
    if (p.ownerId.empty()) p.ownerId = str(owner, "id");
    if (p.ownerId.empty()) {   // spotify:user:<name>
        const std::string ou = str(owner, "uri");
        if (ou.rfind("spotify:user:", 0) == 0) p.ownerId = ou.substr(13);
    }
    p.ownerName = str(owner, "name");
    const json& canEdit = at(at(d, "currentUserCapabilities"), "canEditItems");
    p.owned = !me.empty() && p.ownerId == me;
    p.editable = canEdit.is_boolean() ? canEdit.get<bool>() : p.owned;
    // "Your Episodes" is a real playlist (format "listen-later") the user owns, but it's the podcast queue: not a
    // music playlist to add songs to, rename or delete.
    if (str(d, "format") == "listen-later") p.owned = p.editable = false;
}

Playlist playlistFrom(const json& d, const std::string& me = {}) {
    Playlist p;
    p.id = str(d, "uri");
    p.name = str(d, "name");
    p.description = str(d, "description");
    const json& items = at(at(d, "images"), "items");
    if (items.is_array() && !items.empty()) p.images = imagesFrom(at(items[0], "sources"));
    ownershipFrom(d, me, p);
    return p;
}

// "2022-06-14T16:13:04.660Z" -> unix seconds (0 for the epoch placeholder / garbage).
int64_t isoToUnix(const std::string& iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (iso.size() < 19 || std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    if (y <= 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    const auto days = std::chrono::sys_days(std::chrono::year(y) / std::chrono::month(static_cast<unsigned>(mo)) /
                                            std::chrono::day(static_cast<unsigned>(d)));
    return days.time_since_epoch().count() * 86400LL + h * 3600LL + mi * 60LL + se;
}

std::string lastSegment(const std::string& uri) {
    const size_t p = uri.rfind(':');
    return p == std::string::npos ? uri : uri.substr(p + 1);
}

Artist artistFrom(const json& d) {
    Artist ar;
    ar.id = str(d, "uri");
    ar.name = str(at(d, "profile"), "name");
    if (ar.name.empty()) ar.name = str(d, "name");
    const json& avatar = at(at(d, "visuals"), "avatarImage");
    if (avatar.is_object()) ar.images = imagesFrom(at(avatar, "sources"));
    return ar;
}

Album albumFrom(const json& a, bool withTracks) {
    Album al;
    al.id = str(a, "uri");
    al.name = str(a, "name");
    al.primaryType = str(a, "type");
    al.label = str(a, "label");
    al.firstReleaseDate = dateFrom(at(a, "date"));
    al.images = imagesFrom(at(at(a, "coverArt"), "sources"));
    al.artists = artistRefsFrom(at(a, "artists"));
    if (withTracks && at(a, "tracksV2").is_object()) {
        al.totalTracks = integer(at(a, "tracksV2"), "totalCount");
        AlbumRef ctx{al.id, al.name, al.images};
        const json& items = at(at(a, "tracksV2"), "items");
        if (items.is_array())
            for (const auto& it : items)
                if (at(it, "track").is_object()) {
                    Track t = trackFrom(at(it, "track"), &ctx);
                    if (t.artists.empty()) t.artists = al.artists;
                    al.tracks.push_back(std::move(t));
                }
    }
    if (al.totalTracks == 0) al.totalTracks = static_cast<int>(al.tracks.size());
    return al;
}

std::string plainText(const std::string& html);   // below, with the home-feed parser

} // namespace

void Api::setCredentials(std::string accessToken, std::string spDc) {
    std::lock_guard lock(mutex_);
    accessToken_ = std::move(accessToken);
    spDc_ = std::move(spDc);
}

void Api::setAccessToken(std::string accessToken) {
    std::lock_guard lock(mutex_);
    accessToken_ = std::move(accessToken);
}

bool Api::hasCredentials() const {
    std::lock_guard lock(mutex_);
    return !accessToken_.empty();
}

void Api::setTokenRenewer(std::function<std::string(const std::string&)> renew) {
    std::lock_guard lock(mutex_);
    renew_ = std::move(renew);
}

void Api::setTransport(std::shared_ptr<YoutubeExplode::Http::IHttpClient> transport) {
    std::lock_guard lock(mutex_);
    transport_ = std::move(transport);
}

http::HttpResponse Api::send(const http::HttpRequest& request, const CT& ct) {
    std::shared_ptr<YoutubeExplode::Http::IHttpClient> transport;
    {
        std::lock_guard lock(mutex_);
        transport = transport_;
    }
    return transport ? transport->send(request, ct) : http::send(request, ct);
}

std::string Api::renewToken(const std::string& stale) {
    std::function<std::string(const std::string&)> renew;
    {
        std::lock_guard lock(mutex_);
        renew = renew_;
    }
    return renew ? renew(stale) : std::string();
}

// Self-healing: when Pathfinder rejects the op's hash (HTTP 412 "Invalid query hash": Spotify purged that document
// version), HashRegistry::heal() learns the web player's current hash (throttled, see HashRegistry.h) and the
// request is retried ONCE with it. A 400 that names a variable is a request problem, never a hash refresh.
json Api::query(const std::string& operationName, const json& variables, const CT& ct, const char* acceptLanguage) {
    std::string token, cookie;
    {
        std::lock_guard lock(mutex_);
        token = accessToken_;
        cookie = spDc_;
    }
    if (token.empty()) throw ApiError(401, "Spotify: not authenticated");
    auto& registry = HashRegistry::instance();
    std::string hash = registry.hash(operationName);
    if (hash.empty()) throw ApiError(0, "Spotify " + operationName + ": no persisted-query hash known");

    bool healed = false, renewed = false;   // each retry at most once
    for (;;) {
        json body = {
            {"variables", variables},
            {"operationName", operationName},
            {"extensions", {{"persistedQuery", {{"version", 1}, {"sha256Hash", hash}}}}},
        };

        http::HttpRequest r;
        r.method = "POST";
        r.url = kEndpoint;
        r.headers = {
            {"Authorization", "Bearer " + token},
            {"Content-Type", "application/json"},
            {"Accept", "application/json"},
            {"User-Agent", kUserAgent},
            {"App-Platform", "WebPlayer"},
        };
        if (!cookie.empty()) r.headers.push_back({"Cookie", "sp_dc=" + cookie + ";"});   // none: the logged-out token
        if (acceptLanguage && *acceptLanguage) r.headers.push_back({"Accept-Language", acceptLanguage});
        r.body = body.dump();

        const auto resp = send(r, ct);
        if (resp.statusCode == 401 && !renewed) {   // the token: a renewed one, once (see setTokenRenewer)
            renewed = true;
            if (std::string fresh = renewToken(token); !fresh.empty() && fresh != token) {
                ST_LOG_INFO("spotify", "{}: HTTP 401, once more with a renewed token", operationName);
                token = std::move(fresh);
                continue;
            }
        }
        auto j = resp.isSuccessStatusCode() ? json::parse(resp.body, nullptr, false) : json();
        const bool gqlErrors = at(j, "errors").is_array() && !at(j, "errors").empty();
        if (resp.isSuccessStatusCode() && !gqlErrors) {
            if (j.is_discarded()) throw ApiError(resp.statusCode, "Spotify " + operationName + ": invalid JSON");
            if (!at(j, "data").is_object()) throw ApiError(resp.statusCode, "Spotify " + operationName + ": no data");
            if (healed) ST_LOG_INFO("spotify", "{} succeeded with the refreshed hash", operationName);
            return j["data"];
        }

        // Classify the failure (for a 2xx, only its GraphQL errors: data may contain '$' or "variable" anywhere).
        const std::string detail = gqlErrors ? at(j, "errors").dump() : resp.body;
        const std::string shortDetail = detail.substr(0, std::min<size_t>(detail.size(), 700));
        std::string variable;
        const QueryFailure kind = classifyFailure(resp.statusCode, detail, &variable);
        if (kind == QueryFailure::HashRejected && !healed) {
            healed = true;
            ST_LOG_WARN("spotify", "{} HTTP {}: persisted-query hash {}... rejected ({})", operationName, resp.statusCode,
                        hash.substr(0, 8), shortDetail);
            const std::string fresh = registry.heal(operationName, hash, ct);   // blocking (worker thread)
            if (!fresh.empty() && fresh != hash) {
                ST_LOG_INFO("spotify", "{}: retrying with hash {}... (was {}...)", operationName, fresh.substr(0, 8),
                            hash.substr(0, 8));
                hash = fresh;
                continue;
            }
        } else if (kind == QueryFailure::VariableError) {
            ST_LOG_WARN("spotify",
                        "{} HTTP {}: the query document (hash {}...) rejects our variables{}{}: the request needs "
                        "updating, not the hash. vars={} body={}",
                        operationName, resp.statusCode, hash.substr(0, 8), variable.empty() ? "" : ": $", variable,
                        variables.dump(), shortDetail);
        } else if (kind != QueryFailure::HashRejected) {
            ST_LOG_WARN("spotify", "{} HTTP {} vars={} body={}", operationName, resp.statusCode, variables.dump(),
                        shortDetail);
        } else {   // the healed hash was rejected as well
            ST_LOG_WARN("spotify", "{}: the refreshed hash {}... was rejected too (HTTP {})", operationName,
                        hash.substr(0, 8), resp.statusCode);
        }
        if (gqlErrors)
            throw ApiError(resp.statusCode, "Spotify " + operationName + ": " + str(at(j, "errors")[0], "message"));
        throw ApiError(resp.statusCode, "Spotify " + operationName + " HTTP " + std::to_string(resp.statusCode),
                       parseRetryAfter(resp.header("Retry-After").value_or("")));
    }
}

// ---- Mutations (Pathfinder) -----------------------------------------------------------------------------
// The web-player token only authorizes api-partner (Pathfinder), NOT api.spotify.com/v1 (which 429s). So the
// library/playlist writes go through the internal addToLibrary/removeFromLibrary/add*Playlist mutations.
namespace {
std::string toUri(const char* kind, const std::string& idOrUri) {
    return idOrUri.rfind("spotify:", 0) == 0 ? idOrUri : std::string("spotify:") + kind + ":" + idOrUri;
}
std::vector<std::string> toUris(const char* kind, const std::vector<std::string>& in) {
    std::vector<std::string> out;
    out.reserve(in.size());
    for (const auto& s : in) out.push_back(toUri(kind, s));
    return out;
}
} // namespace

bool Api::setTracksSaved(const std::vector<std::string>& ids, bool saved, const CT& ct) {
    if (ids.empty()) return true;
    try {
        query(saved ? "addToLibrary" : "removeFromLibrary", json{{"libraryItemUris", toUris("track", ids)}}, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "setTracksSaved failed: {}", e.what());
        return false;
    }
}
bool Api::setAlbumsSaved(const std::vector<std::string>& ids, bool saved, const CT& ct) {
    if (ids.empty()) return true;
    try {
        query(saved ? "addToLibrary" : "removeFromLibrary", json{{"libraryItemUris", toUris("album", ids)}}, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "setAlbumsSaved failed: {}", e.what());
        return false;
    }
}
bool Api::setArtistsFollowed(const std::vector<std::string>& ids, bool follow, const CT& ct) {
    if (ids.empty()) return true;
    try {
        query(follow ? "addToLibrary" : "removeFromLibrary", json{{"libraryItemUris", toUris("artist", ids)}}, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "setArtistsFollowed failed: {}", e.what());
        return false;
    }
}
// ---- Playlist items (Pathfinder; web-player bundle web-player.da8b87c8.js, class pj) ------------------------
//   add:    {playlistUri, playlistItemUris:[uri...], newPosition:{moveType, fromUid}}
//   remove: {playlistUri, uids:[uid...]}       (row uids from fetchPlaylist content.items[].uid)
//   move:   {playlistUri, uids:[uid...], newPosition}   (moveItemsInPlaylist, web-player.c039845d.js 2026-10-06)
// newPosition (pM): {moveType: TOP_OF_PLAYLIST | BOTTOM_OF_PLAYLIST | BEFORE_UID | AFTER_UID, fromUid: uid | null}.
namespace {
json positionJson(const PlaylistPosition& p) {
    using K = PlaylistPosition::Kind;
    switch (p.kind) {
    case K::Top: return {{"moveType", "TOP_OF_PLAYLIST"}, {"fromUid", nullptr}};
    case K::BeforeUid: return {{"moveType", "BEFORE_UID"}, {"fromUid", p.uid}};
    case K::AfterUid: return {{"moveType", "AFTER_UID"}, {"fromUid", p.uid}};
    default: return {{"moveType", "BOTTOM_OF_PLAYLIST"}, {"fromUid", nullptr}};
    }
}
bool positionValid(const PlaylistPosition& p) {
    using K = PlaylistPosition::Kind;
    return (p.kind != K::BeforeUid && p.kind != K::AfterUid) || !p.uid.empty();
}
} // namespace

bool Api::addToPlaylist(const std::string& playlistUri, const std::vector<std::string>& trackUris, const CT& ct) {
    return insertIntoPlaylist(playlistUri, trackUris, PlaylistPosition{}, ct);
}
bool Api::insertIntoPlaylist(const std::string& playlistUri, const std::vector<std::string>& trackUris,
                             const PlaylistPosition& at, const CT& ct) {
    if (trackUris.empty()) return true;
    if (!positionValid(at)) return false;
    const json vars{{"playlistUri", toUri("playlist", playlistUri)},
                    {"playlistItemUris", toUris("track", trackUris)},
                    {"newPosition", positionJson(at)}};
    try {
        query("addToPlaylist", vars, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "addToPlaylist failed: {}", e.what());
        return false;
    }
}
bool Api::moveInPlaylist(const std::string& playlistUri, const std::vector<std::string>& uids, const PlaylistPosition& to,
                         const CT& ct) {
    if (uids.empty()) return true;
    if (!positionValid(to) || std::any_of(uids.begin(), uids.end(), [](const std::string& u) { return u.empty(); }))
        return false;
    const json vars{{"playlistUri", toUri("playlist", playlistUri)}, {"uids", uids}, {"newPosition", positionJson(to)}};
    try {
        query("moveItemsInPlaylist", vars, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "moveItemsInPlaylist failed: {}", e.what());
        return false;
    }
}
bool Api::removeFromPlaylist(const std::string& playlistUri, const std::vector<std::string>& uids, const CT& ct) {
    std::vector<std::string> clean;
    for (const auto& u : uids)
        if (!u.empty()) clean.push_back(u);
    if (clean.empty()) return uids.empty();
    const json vars{{"playlistUri", toUri("playlist", playlistUri)}, {"uids", clean}};
    try {
        query("removeFromPlaylist", vars, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "removeFromPlaylist failed: {}", e.what());
        return false;
    }
}

// ---- Playlist service (spclient /playlist/v2) — what the web player's RootlistAPI / playlist editor call ---------
// Bodies are the JSON form of Spotify's playlist4 protos (ts-proto toJSON: enums as strings):
//   create:   POST /playlist                 Delta{ops:[UPDATE_LIST_ATTRIBUTES{name}], info}  -> {uri, revision}
//   rename:   POST /playlist/<id>/changes    ListChanges{deltas:[Delta]}
//   details:  the same, UPDATE_LIST_ATTRIBUTES{newAttributes:{values:{name, description, picture}, noValue:[kinds]}}
//             (web player hW); a new picture first goes to image-upload.spotify.com/v4/playlist (raw JPEG ->
//             {uploadToken}, hz) and POST /playlist/<id>/register-image {uploadToken} -> {picture} (hY)
//   rootlist: GET /user/<u>/rootlist?decorate=...  and  POST /user/<u>/rootlist/changes  ListChanges (ADD / REM)
json Api::playlistService(const char* method, const std::string& path, const json* body, const CT& ct) {
    return spclient(method, std::string(kPlaylistService) + path, body, ct);
}

json Api::spclient(const char* method, const std::string& url, const json* body, const CT& ct, int quietStatus,
                   const char* acceptLanguage) {
    std::string token, cookie;
    {
        std::lock_guard lock(mutex_);
        token = accessToken_;
        cookie = spDc_;
    }
    if (token.empty()) throw ApiError(401, "Spotify: not authenticated");

    http::HttpRequest r;
    r.method = method;
    r.url = url;
    r.headers = {
        {"Authorization", "Bearer " + token},
        {"Accept", "application/json"},
        {"User-Agent", kUserAgent},
        {"App-Platform", "WebPlayer"},
        {"Origin", "https://open.spotify.com"},
        {"Referer", "https://open.spotify.com/"},
        {"Cookie", "sp_dc=" + cookie + ";"},
    };
    if (acceptLanguage && *acceptLanguage) r.headers.push_back({"Accept-Language", acceptLanguage});
    if (body) {
        r.headers.push_back({"Content-Type", "application/json;charset=UTF-8"});
        r.body = body->dump();
    }
    auto resp = send(r, ct);
    if (resp.statusCode == 401) {   // a renewed token, once (see setTokenRenewer)
        if (std::string fresh = renewToken(token); !fresh.empty() && fresh != token) {
            r.headers[0].second = "Bearer " + fresh;
            resp = send(r, ct);
        }
    }
    const std::string host = "https://spclient.wg.spotify.com";
    const std::string path = url.rfind(host, 0) == 0 ? url.substr(host.size()) : url;
    const std::string where = std::string(method) + " " + path.substr(0, path.find('?'));
    if (!resp.isSuccessStatusCode()) {
        if (resp.statusCode != quietStatus)
            ST_LOG_WARN("spotify", "spclient {} HTTP {} body={}", where, resp.statusCode,
                        resp.body.substr(0, std::min<size_t>(resp.body.size(), 500)));
        throw ApiError(resp.statusCode, "Spotify " + where + " HTTP " + std::to_string(resp.statusCode),
                       parseRetryAfter(resp.header("Retry-After").value_or("")));
    }
    if (resp.body.empty()) return json();
    auto j = json::parse(resp.body, nullptr, false);
    return j.is_discarded() ? json() : j;
}

// The server parses these strictly: send exactly what the web player's ts-proto toJSON emits — defaults (false,
// empty lists) omitted, and no field the message doesn't have (the create body is `Ops`, which has no `info`).
namespace {
json webPlayerInfo() { return json{{"source", {{"client", "WEBPLAYER"}}}}; }
json listChanges(json ops) {   // ListChanges{deltas:[Delta{ops, info}]}
    return json{{"deltas", json::array({json{{"ops", std::move(ops)}, {"info", webPlayerInfo()}}})}};
}
json nameOp(const std::string& name, const std::string& description) {
    json values{{"name", name}};
    if (!description.empty()) values["description"] = description;
    return json{{"kind", "UPDATE_LIST_ATTRIBUTES"}, {"updateListAttributes", {{"newAttributes", {{"values", std::move(values)}}}}}};
}
int64_t unixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace

std::string Api::username() const {
    std::lock_guard lock(mutex_);
    return username_;
}
void Api::setUsername(std::string username) {
    std::lock_guard lock(mutex_);
    username_ = std::move(username);
}

json Api::rootlist(const CT& ct) {
    std::string user = username();
    if (user.empty()) user = me(ct).username;
    if (user.empty()) throw ApiError(0, "Spotify: unknown username");
    const std::string path = "/user/" + http::urlEncode(user) +
                             "/rootlist?decorate=revision%2Clength%2Cattributes%2Ctimestamp%2Cowner%2Ccapabilities"
                             "&bustCache=" +
                             std::to_string(unixMs());
    return playlistService("GET", path, nullptr, ct);
}

void Api::rootlistChanges(const json& ops, const CT& ct) {
    std::string user = username();
    if (user.empty()) user = me(ct).username;
    if (user.empty()) throw ApiError(0, "Spotify: unknown username");
    const json body = listChanges(ops);
    playlistService("POST", "/user/" + http::urlEncode(user) + "/rootlist/changes", &body, ct);
}

std::vector<std::string> Api::rootlistPlaylists(const CT& ct) {
    const json root = rootlist(ct);
    std::vector<std::string> out;
    const json& items = at(at(root, "contents"), "items");
    if (items.is_array())
        for (const auto& it : items) {
            const std::string uri = str(it, "uri");
            if (uri.rfind("spotify:playlist:", 0) == 0) out.push_back(uri);
        }
    return out;
}

std::string Api::createPlaylist(const std::string& name, const std::string& description, const CT& ct) {
    if (name.empty()) return {};
    std::string uri;
    try {
        const json body{{"ops", json::array({nameOp(name, description)})}};   // Ops{ops} (no info)
        const json created = playlistService("POST", "/playlist", &body, ct);
        uri = str(created, "uri");
        if (uri.rfind("spotify:playlist:", 0) != 0) {
            ST_LOG_WARN("spotify", "createPlaylist: no playlist uri in the response");
            return {};
        }
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "createPlaylist failed: {}", e.what());
        return {};
    }
    // A new playlist exists on its own; the web player then adds it to the top of the user's rootlist (library).
    try {
        const json item{{"uri", uri}, {"attributes", {{"timestamp", std::to_string(unixMs())}}}};
        const json ops = json::array(
            {json{{"kind", "ADD"}, {"add", {{"addFirst", true}, {"items", json::array({item})}}}}});
        rootlistChanges(ops, ct);
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "createPlaylist: adding {} to the library failed: {}", uri, e.what());
        return {};
    }
    ST_LOG_INFO("spotify", "created playlist {}", uri);
    return uri;
}

bool Api::renamePlaylist(const std::string& playlistUri, const std::string& name, const CT& ct) {
    if (name.empty() || playlistUri.empty()) return false;
    try {
        const json body = listChanges(json::array({nameOp(name, {})}));
        playlistService("POST", "/playlist/" + lastSegment(playlistUri) + "/changes", &body, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "renamePlaylist failed: {}", e.what());
        return false;
    }
}

std::string Api::uploadPlaylistImage(const std::vector<uint8_t>& jpeg, const CT& ct) {
    std::string token;
    {
        std::lock_guard lock(mutex_);
        token = accessToken_;
    }
    if (token.empty()) throw ApiError(401, "Spotify: not authenticated");
    // The web player sends this one without its global headers (no client token / app platform): auth + the image.
    http::HttpRequest r;
    r.method = "POST";
    r.url = "https://image-upload.spotify.com/v4/playlist";
    r.headers = {
        {"Authorization", "Bearer " + token},
        {"Content-Type", "image/jpeg"},
        {"Accept", "application/json"},
        {"User-Agent", kUserAgent},
        {"Origin", "https://open.spotify.com"},
        {"Referer", "https://open.spotify.com/"},
    };
    r.body.assign(reinterpret_cast<const char*>(jpeg.data()), jpeg.size());
    auto resp = send(r, ct);
    if (resp.statusCode == 401) {   // a renewed token, once (see setTokenRenewer)
        if (std::string fresh = renewToken(token); !fresh.empty() && fresh != token) {
            r.headers[0].second = "Bearer " + fresh;
            resp = send(r, ct);
        }
    }
    if (!resp.isSuccessStatusCode()) {
        ST_LOG_WARN("spotify", "image upload HTTP {} body={}", resp.statusCode,
                    resp.body.substr(0, std::min<size_t>(resp.body.size(), 300)));
        throw ApiError(resp.statusCode, "Spotify image upload HTTP " + std::to_string(resp.statusCode));
    }
    const json j = json::parse(resp.body, nullptr, false);
    const std::string uploadToken = str(j, "uploadToken");
    if (uploadToken.empty()) throw ApiError(0, "Spotify image upload: no upload token");
    return uploadToken;
}

bool Api::updatePlaylistDetails(const std::string& playlistUri, const PlaylistDetailsChange& change, const CT& ct) {
    using Cover = PlaylistDetailsChange::Cover;
    if (playlistUri.rfind("spotify:playlist:", 0) != 0 || (change.name && change.name->empty())) return false;
    if (change.empty()) return true;
    if (change.cover == Cover::Set && change.jpeg.empty()) return false;
    const std::string id = lastSegment(playlistUri);
    try {
        json values = json::object();
        json noValue = json::array();
        if (change.cover == Cover::Set) {
            const std::string uploadToken = uploadPlaylistImage(change.jpeg, ct);
            const json body{{"uploadToken", uploadToken}};
            const json reg = playlistService("POST", "/playlist/" + id + "/register-image", &body, ct);
            const std::string picture = str(reg, "picture");   // bytes (base64), passed on as they came
            if (picture.empty()) throw ApiError(0, "register-image: no picture id");
            values["picture"] = picture;
        } else if (change.cover == Cover::Remove) {
            noValue.push_back("LIST_PICTURE");
        }
        if (change.name) values["name"] = *change.name;
        if (change.description) {
            if (change.description->empty()) noValue.push_back("LIST_DESCRIPTION");
            else values["description"] = *change.description;
        }
        json attrs{{"values", std::move(values)}};
        if (!noValue.empty()) attrs["noValue"] = std::move(noValue);
        const json op{{"kind", "UPDATE_LIST_ATTRIBUTES"}, {"updateListAttributes", {{"newAttributes", std::move(attrs)}}}};
        const json body = listChanges(json::array({op}));
        playlistService("POST", "/playlist/" + id + "/changes", &body, ct);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "updatePlaylistDetails failed: {}", e.what());
        return false;
    }
}

bool Api::deletePlaylist(const std::string& playlistUri, const CT& ct) {
    if (playlistUri.rfind("spotify:playlist:", 0) != 0) return false;
    try {
        const json rem{{"itemsAsKey", true}, {"items", json::array({json{{"uri", playlistUri}}})}};
        const json ops = json::array({json{{"kind", "REM"}, {"rem", rem}}});
        rootlistChanges(ops, ct);
        ST_LOG_INFO("spotify", "removed playlist {} from the library", playlistUri);
        return true;
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "deletePlaylist failed: {}", e.what());
        return false;
    }
}
std::vector<bool> Api::tracksSaved(const std::vector<std::string>& ids, const CT& ct) {
    std::vector<bool> out(ids.size(), false);
    if (ids.empty()) return out;
    try {
        const json data = query("areEntitiesInLibrary", json{{"uris", toUris("track", ids)}}, ct);
        // Response shape: data.lookup[] of { _uri, data: { saved: bool } } (parsed defensively).
        const json& lookup = at(data, "lookup");
        if (lookup.is_array())
            for (size_t i = 0; i < ids.size() && i < lookup.size(); ++i) {
                const json& e = lookup[i];
                const json& sv = at(at(e, "data"), "saved");
                if (sv.is_boolean()) out[i] = sv.get<bool>();
                else if (at(e, "saved").is_boolean()) out[i] = at(e, "saved").get<bool>();
            }
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "tracksSaved failed: {}", e.what());
    }
    return out;
}

UserProfile Api::me(const CT& ct) {
    const json data = query("profileAttributes", json::object(), ct);
    const json& p = at(at(data, "me"), "profile");
    UserProfile u;
    u.id = str(p, "uri");
    u.name = str(p, "name");
    u.username = str(p, "username");
    const json& src = at(at(p, "avatar"), "sources");
    if (src.is_array() && !src.empty()) u.imageUrl = str(src.back(), "url"); // largest last
    if (!u.username.empty()) setUsername(u.username);
    return u;
}

namespace {
// `flatten`: playlists inside folders are listed too (folder rows themselves are skipped by the parser).
json libraryVariables(const char* filter, int offset = 0, bool flatten = false) {
    return json{
        {"order", nullptr},
        {"textFilter", ""},
        {"features", {"LIKED_SONGS", "YOUR_EPISODES_V2", "PRERELEASES", "PRERELEASES_V2", "EVENTS"}},
        {"filters", {filter}},
        {"limit", 50},
        {"offset", offset},
        {"flatten", flatten},
        {"expandedFolders", json::array()},
        {"folderUri", nullptr},
        {"includeFoldersWhenFlattening", true},
    };
}
// A libraryV3 item's wrapper: { addedAt:{isoString}, playedAt:{isoString}, pinned, item:{...} } (each may be missing).
LibraryEntry entryOf(const json& entry) {
    LibraryEntry e;
    e.addedAt = isoToUnix(str(at(entry, "addedAt"), "isoString"));
    e.playedAt = isoToUnix(str(at(entry, "playedAt"), "isoString"));
    const json& pinned = at(entry, "pinned");
    e.pinned = pinned.is_boolean() && pinned.get<bool>();
    return e;
}

// Albums / artists: libraryV3 pages (`fetch(offset)` -> data) until totalCount, capped like the playlists. A later page
// that fails keeps what the earlier ones gave.
template <class T, class Fetch, class Parse>
std::vector<T> libraryPaged(const char* filter, Fetch fetch, Parse parse, LibraryEntries* outEntries) {
    std::vector<T> out;
    std::unordered_set<std::string> seen;
    for (int offset = 0, page = 0; page < 20; ++page) {
        json data;
        try {
            data = fetch(offset);
        } catch (const std::exception& e) {
            if (page == 0) throw;
            ST_LOG_WARN("spotify", "libraryV3 {} page at {} failed: {}", filter, offset, e.what());
            break;
        }
        const json& lib = at(at(data, "me"), "libraryV3");
        const json& items = at(lib, "items");
        if (!items.is_array() || items.empty()) break;
        for (const auto& entry : items) {
            const json& d = at(at(entry, "item"), "data");
            if (!d.is_object() || str(d, "uri").empty()) continue;
            T v = parse(d);
            if (v.id.empty() || !seen.insert(v.id).second) continue;
            if (outEntries) (*outEntries)[v.id] = entryOf(entry);
            out.push_back(std::move(v));
        }
        offset += static_cast<int>(items.size());
        if (offset >= integer(lib, "totalCount")) break;
    }
    return out;
}
} // namespace

std::vector<Playlist> Api::libraryPlaylists(const CT& ct, PlaylistTree* outTree, LibraryEntries* outEntries) {
    const std::string me = username();
    std::vector<Playlist> out;
    std::unordered_set<std::string> seen;
    int libTotal = 0;   // libraryV3 totalCount (logged: shows whether the pseudo-playlists count toward paging)
    static std::atomic<bool> loggedShape{false};
    // libraryV3 pages 50 at a time; follow totalCount (capped so a pathological library can't loop forever).
    for (int offset = 0, page = 0; page < 20; ++page) {
        json data;
        try {
            data = query("libraryV3", libraryVariables("Playlists", offset, /*flatten=*/true), ct);
        } catch (const std::exception& e) {
            if (page == 0) throw;   // nothing to show; later pages: keep what we have
            ST_LOG_WARN("spotify", "libraryV3 playlists page at {} failed: {}", offset, e.what());
            break;
        }
        const json& lib = at(at(data, "me"), "libraryV3");
        const json& items = at(lib, "items");
        if (!items.is_array() || items.empty()) break;
        for (const auto& entry : items) {
            const json& wrap = at(entry, "item");
            const json& d = at(wrap, "data");
            if (!d.is_object()) continue;
            const std::string tn = str(wrap, "__typename");
            Playlist p;
            if (tn.find("PseudoPlaylist") != std::string::npos || str(d, "__typename") == "PseudoPlaylist") {
                p.id = str(d, "uri");
                // Shown as is in the sidebar / library: the app's name for it in the UI language.
                p.name = p.id == kLikedSongsUri ? toUtf8(tr(L"Beğenilen Şarkılar")) : str(d, "name");
                p.totalTracks = integer(d, "count");
                p.images = imagesFrom(at(at(d, "image"), "sources"));
                p.ownerId = me;   // Liked Songs / Your Episodes: the user's, but not editable as a playlist
            } else {
                if (str(d, "__typename") != "Playlist") {   // folders are flattened away; skip unknowns
                    // A folder (spotify:user:<u>:folder:<group id>): only its pin / times, under the rootlist's id.
                    std::string fu = str(d, "uri");
                    if (fu.empty()) fu = str(wrap, "_uri");
                    if (const size_t k = fu.find(":folder:"); outEntries && k != std::string::npos)
                        (*outEntries)["folder:" + fu.substr(k + 8)] = entryOf(entry);
                    continue;
                }
                p = playlistFrom(d, me);
                p.countKnown = false;   // libraryV3 carries no track count; filled from the rootlist below
                if (!loggedShape.exchange(true)) {
                    const std::string raw = entry.dump();
                    ST_LOG_DEBUG("spotify", "libraryV3 playlist item (keys for counts): {}",
                                 raw.substr(0, std::min<size_t>(raw.size(), 1200)));
                }
            }
            if (!p.id.empty() && seen.insert(p.id).second) {
                if (outEntries) (*outEntries)[p.id] = entryOf(entry);
                out.push_back(std::move(p));
            }
        }
        offset += static_cast<int>(items.size());
        libTotal = integer(lib, "totalCount");
        if (offset >= libTotal) break;
    }

    // Track counts: the rootlist decorated with `length` lists every playlist the user has with its size. It also
    // brackets folders with spotify:start-group / end-group items (the folder tree).
    try {
        const json root = rootlist(ct);
        const json& items = at(at(root, "contents"), "items");
        const json& metas = at(at(root, "contents"), "metaItems");
        std::unordered_map<std::string, int> lengths;
        if (items.is_array() && metas.is_array()) {
            // metaItems runs parallel to items; should the folder markers ever come without one, pair the metas with
            // the other items only.
            std::vector<size_t> rows;
            for (size_t i = 0; i < items.size(); ++i)
                if (metas.size() == items.size() || str(items[i], "uri").rfind("spotify:playlist:", 0) == 0) rows.push_back(i);
            if (rows.size() == metas.size())
                for (size_t k = 0; k < rows.size(); ++k) {
                    const std::string uri = str(items[rows[k]], "uri");
                    if (uri.rfind("spotify:playlist:", 0) == 0 && metas[k].is_object())
                        lengths[uri] = integer(metas[k], "length");   // proto3 JSON omits a zero length
                }
        }
        if (outTree) *outTree = parsePlaylistTree(root);
        for (auto& p : out)
            if (auto it = lengths.find(p.id); it != lengths.end()) {
                p.totalTracks = it->second;
                p.countKnown = true;
            }
        ST_LOG_INFO("spotify", "playlists: {} listed (libraryV3 totalCount {}); rootlist: {} items, {} with a length, {} folders",
                    out.size(), libTotal, items.is_array() ? items.size() : 0, lengths.size(),
                    outTree ? outTree->folders.size() : 0);
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "rootlist (playlist counts) failed: {}", e.what());
    }
    return out;
}

std::vector<Album> Api::libraryAlbums(const CT& ct, LibraryEntries* outEntries) {
    return libraryPaged<Album>(
        "Albums", [&](int offset) { return query("libraryV3", libraryVariables("Albums", offset), ct); },
        [](const json& d) { return albumFrom(d, false); }, outEntries);
}

std::vector<Artist> Api::libraryArtists(const CT& ct, LibraryEntries* outEntries) {
    return libraryPaged<Artist>(
        "Artists", [&](int offset) { return query("libraryV3", libraryVariables("Artists", offset), ct); },
        [](const json& d) { return artistFrom(d); }, outEntries);
}

// Liked Songs via the fetchLibraryTracks GraphQL op (the collection URI is not a playlist, so fetchPlaylist
// rejects it). Response lives under data.me.library.tracks.
Page<Track> Api::savedTracks(int offset, int limit, const CT& ct, Playlist* outMeta) {
    const json vars{{"offset", offset}, {"limit", limit}, {"order", nullptr}};
    const json data = query("fetchLibraryTracks", vars, ct);

    Page<Track> page;
    page.offset = offset;
    const json& tracks = at(at(at(data, "me"), "library"), "tracks");
    page.total = integer(tracks, "totalCount");
    const json& items = at(tracks, "items");
    if (items.is_array())
        for (const auto& it : items) {
            const json& tw = at(it, "track");   // { _uri, data:{...Track} }  — uri lives on the wrapper
            const json& d = at(tw, "data");
            if (!d.is_object()) continue;
            Track t = trackFrom(d);
            if (t.id.empty()) t.id = str(tw, "_uri");
            if (t.id.empty()) continue;
            t.addedAt = isoToUnix(str(at(it, "addedAt"), "isoString"));
            page.items.push_back(std::move(t));
        }
    const int raw = items.is_array() ? static_cast<int>(items.size()) : 0;   // skipped rows still take an offset
    page.nextOffset = offset + raw;
    page.hasMore = raw > 0 && page.nextOffset < page.total;
    if (outMeta) {
        outMeta->id = kLikedSongsUri;
        outMeta->name = toUtf8(tr(L"Beğenilen Şarkılar"));
        outMeta->totalTracks = page.total;
    }
    return page;
}

Page<Track> Api::playlistTracks(const std::string& uri, int offset, int limit, const CT& ct, Playlist* outMeta,
                                std::string* outOwner) {
    if (uri == kLikedSongsUri) return savedTracks(offset, limit, ct, outMeta);
    // fetchPlaylist requires enableWatchFeedEntrypoint (Boolean!) — omitting it 400s with VALIDATION_INVALID_TYPE_VARIABLE.
    const json vars{{"uri", uri}, {"offset", offset}, {"limit", limit}, {"enableWatchFeedEntrypoint", false}};
    const json data = query("fetchPlaylist", vars, ct);

    const json& pv2 = at(data, "playlistV2");
    if (outMeta && pv2.is_object()) {
        outMeta->id = str(pv2, "uri").empty() ? uri : str(pv2, "uri");
        outMeta->name = str(pv2, "name");
        outMeta->description = plainText(str(pv2, "description"));   // the header shows text, not HTML
        const json& imgItems = at(at(pv2, "images"), "items");
        if (imgItems.is_array() && !imgItems.empty()) outMeta->images = imagesFrom(at(imgItems[0], "sources"));
        ownershipFrom(pv2, username(), *outMeta);
        outMeta->totalTracks = integer(at(pv2, "content"), "totalCount");
        outMeta->countKnown = at(pv2, "content").is_object();
    }
    if (outOwner) {
        const json& owner = at(at(pv2, "ownerV2"), "data");
        *outOwner = str(owner, "name");
        if (outOwner->empty()) *outOwner = str(at(pv2, "owner"), "name");
    }

    Page<Track> page;
    page.offset = offset;
    const json& content = at(pv2, "content");
    if (content.is_object()) {
        page.total = integer(content, "totalCount");
        const json& items = at(content, "items");
        if (items.is_array()) {
            for (const auto& it : items) {
                const json& d = at(at(it, "itemV2"), "data");
                if (!d.is_object() || str(d, "__typename") != "Track") continue;
                Track t = trackFrom(d);
                t.uid = str(it, "uid");   // the row id removeFromPlaylist needs
                t.addedAt = isoToUnix(str(at(it, "addedAt"), "isoString"));
                page.items.push_back(std::move(t));
            }
            // Skipped rows (episodes, unavailable items) still occupy server offsets: page on from the raw count,
            // or the next page would repeat rows (and a duplicated row uid would be "removed" twice locally).
            const int raw = static_cast<int>(items.size());
            page.nextOffset = offset + raw;
            page.hasMore = raw > 0 && page.nextOffset < page.total;
            return page;
        }
    } else if (at(at(data, "me"), "library").is_object()) {
        // savedTracks-style shape (data.me.library.tracks)
        const json& tracks = at(at(at(data, "me"), "library"), "tracks");
        page.total = integer(tracks, "totalCount");
        const json& items = at(tracks, "items");
        if (items.is_array())
            for (const auto& it : items) {
                const json& d = at(at(it, "track"), "data");
                if (d.is_object()) page.items.push_back(trackFrom(d));
            }
    }
    page.hasMore = offset + static_cast<int>(page.items.size()) < page.total;
    return page;
}

Album Api::album(const std::string& uri, const CT& ct) {
    const json vars{{"uri", uri}, {"offset", 0}, {"limit", 50}};
    const json data = query("getAlbum", vars, ct);
    const json& a = at(data, "albumUnion");
    if (!a.is_object()) throw ApiError(404, "album not found");
    return albumFrom(a, true);
}

// ---- Search ------------------------------------------------------------------------------------------------------
// searchDesktop (the overview) and the per-kind queries all answer data.searchV2 with one page per kind:
//   tracksV2:{totalCount, pagingInfo:{limit, nextOffset|null}, items:[{item:{__typename:"TrackResponseWrapper",
//             data:{...Track}}, matchedFields}]}
//   albumsV2 / artists / playlists / podcasts / users: {totalCount, pagingInfo, items:[{__typename:"<T>ResponseWrapper",
//             data:{__typename:"<T>", ...}}]}
// podcasts: data {uri, name, publisher:{name}, coverArt:{sources}, mediaType, topics}; users: data {uri, id, username,
// displayName, avatar:{sources}} (the web player's search mapper: name = displayName || username). An anonymous token
// finds only well-known accounts (a person's name: an empty page with limit 0). Wrappers of other types ("NotFound",
// restricted content) are skipped.
namespace {

const char* searchOperation(SearchKind k) {
    switch (k) {
    case SearchKind::Tracks: return "searchTracks";
    case SearchKind::Albums: return "searchAlbums";
    case SearchKind::Artists: return "searchArtists";
    case SearchKind::Playlists: return "searchPlaylists";
    case SearchKind::Shows: return "searchPodcasts";
    case SearchKind::Profiles: return "searchUsers";
    }
    return "searchTracks";
}
const char* searchKey(SearchKind k) {
    switch (k) {
    case SearchKind::Tracks: return "tracksV2";
    case SearchKind::Albums: return "albumsV2";
    case SearchKind::Artists: return "artists";
    case SearchKind::Playlists: return "playlists";
    case SearchKind::Shows: return "podcasts";
    case SearchKind::Profiles: return "users";
    }
    return "tracksV2";
}

// A wrapper's data object when it is of `typeName` ("" = any with a uri).
const json* searchItem(const json& it, const char* typeName) {
    const json& inner = at(it, "item").is_object() ? at(it, "item") : it;
    const json& d = at(inner, "data");
    if (!d.is_object()) return nullptr;
    const std::string tn = str(d, "__typename");
    if (*typeName && !tn.empty() && tn != typeName) return nullptr;
    return str(d, "uri").empty() ? nullptr : &d;
}

Profile profileFrom(const json& d) {
    Profile p;
    p.id = str(d, "uri");
    if (p.id.empty() && !str(d, "username").empty()) p.id = "spotify:user:" + str(d, "username");
    p.name = str(d, "displayName");
    if (p.name.empty()) p.name = str(d, "name");
    if (p.name.empty()) p.name = str(d, "username");
    if (p.name.empty() && p.id.rfind("spotify:user:", 0) == 0) p.name = p.id.substr(13);
    p.images = imagesFrom(at(at(d, "avatar"), "sources"));
    return p;
}

// Search results carry the playlist's description as HTML and no track count.
Playlist searchPlaylistFrom(const json& d) {
    Playlist p = playlistFrom(d);
    p.description = plainText(p.description);
    p.countKnown = false;
    return p;
}

template <class T, class Parse>
void collect(const json& page, const char* typeName, std::vector<T>& out, Parse parse) {
    const json& items = at(page, "items");
    if (!items.is_array()) return;
    for (const auto& it : items)
        if (const json* d = searchItem(it, typeName)) {
            T v = parse(*d);
            if (!v.id.empty()) out.push_back(std::move(v));
        }
}

void collectKind(SearchKind kind, const json& page, SearchResults& out) {
    switch (kind) {
    case SearchKind::Tracks: collect(page, "Track", out.tracks, [](const json& d) { return trackFrom(d); }); break;
    case SearchKind::Albums: collect(page, "Album", out.albums, [](const json& d) { return albumFrom(d, false); }); break;
    case SearchKind::Artists: collect(page, "Artist", out.artists, artistFrom); break;
    case SearchKind::Playlists: collect(page, "Playlist", out.playlists, searchPlaylistFrom); break;
    case SearchKind::Shows: collect(page, "Podcast", out.shows, Api::parseShow); break;
    case SearchKind::Profiles: collect(page, "User", out.profiles, profileFrom); break;
    }
}

constexpr SearchKind kSearchKinds[] = {SearchKind::Tracks,    SearchKind::Albums, SearchKind::Artists,
                                       SearchKind::Playlists, SearchKind::Shows,  SearchKind::Profiles};

} // namespace

// topResultsV2: {itemsV2:[{item:{__typename:"<T>ResponseWrapper", data:{__typename:"<T>", uri, ...}}, matchedFields}],
// featured:[...]} — the first item is what the web player shows as "Top result". Only a kind the lists hold counts
// (an episode or a genre on top leaves it empty: the page then picks one itself).
SearchResults Api::parseSearch(const json& s) {
    SearchResults out;
    for (const SearchKind k : kSearchKinds) collectKind(k, at(s, searchKey(k)), out);
    const json& top = at(at(s, "topResultsV2"), "itemsV2");
    if (top.is_array() && !top.empty()) {
        const json& d = at(at(top[0], "item"), "data");
        const std::string tn = str(d, "__typename");
        if (tn == "Artist" || tn == "Track" || tn == "Album" || tn == "Playlist" || tn == "Podcast" || tn == "User")
            out.topResult = str(d, "uri");
    }
    return out;
}

SearchResults Api::search(const std::string& q, int limit, const CT& ct) {
    const json vars{
        {"searchTerm", q},         {"offset", 0},
        {"limit", limit},          {"numberOfTopResults", 5},
        {"includeAudiobooks", false}, {"includeArtistHasConcertsField", false},
        {"includePreReleases", false}, {"includeLocalConcertsField", false},
        {"includeAuthors", false},
    };
    const json data = query("searchDesktop", vars, ct);
    return parseSearch(at(data, "searchV2"));
}

SearchBatch Api::parseSearchBatch(SearchKind kind, const json& data) {
    SearchBatch b;
    const json& page = at(at(data, "searchV2"), searchKey(kind));
    collectKind(kind, page, b.results);
    b.total = integer(page, "totalCount");
    const json& next = at(at(page, "pagingInfo"), "nextOffset");
    const json& items = at(page, "items");
    const bool rows = items.is_array() && !items.empty();
    if (next.is_number_integer()) b.nextOffset = rows ? next.get<int>() : -1;
    return b;
}

SearchBatch Api::searchMore(SearchKind kind, const std::string& q, int offset, int limit, const CT& ct) {
    // What the web player's search tabs send (xpui-routes-search, getSearchCategoryResults).
    const json vars{
        {"searchTerm", q},
        {"offset", offset},
        {"limit", limit},
        {"numberOfTopResults", limit},
        {"includeAudiobooks", true},
        {"includePreReleases", false},
        {"includeAlbumPreReleases", false},
        {"includeAuthors", false},
        {"includeEpisodeContentRatingsV2", false},
    };
    SearchBatch b = parseSearchBatch(kind, query(searchOperation(kind), vars, ct));
    if (b.nextOffset >= 0 && b.nextOffset <= offset) b.nextOffset = -1;   // never page in place
    return b;
}

// ---- Podcasts (shows) --------------------------------------------------------------------------------------------
// A show as search, libraryV3 and queryShowMetadataV2 give it: {__typename:"Podcast", uri, name, publisher:{name},
// coverArt:{sources}, mediaType, description (plain), htmlDescription}. Audiobooks share the wrapper: skipped.
PodcastShow Api::parseShow(const json& d) {
    PodcastShow s;
    const std::string tn = str(d, "__typename");
    if (!tn.empty() && tn != "Podcast") return s;
    s.id = str(d, "uri");
    if (s.id.rfind("spotify:show:", 0) != 0) {
        s.id.clear();
        return s;
    }
    s.name = str(d, "name");
    s.publisher = str(at(d, "publisher"), "name");
    s.description = str(d, "description");
    if (s.description.empty()) s.description = plainText(str(d, "htmlDescription"));
    s.images = imagesFrom(at(at(d, "coverArt"), "sources"));
    s.mediaType = str(d, "mediaType");
    if (s.name.empty()) s.id.clear();
    return s;
}

std::vector<PodcastShow> Api::parseLibraryShows(const json& data, int* totalCount) {
    std::vector<PodcastShow> out;
    const json& lib = at(at(data, "me"), "libraryV3");
    if (totalCount) *totalCount = integer(lib, "totalCount");
    const json& items = at(lib, "items");
    if (!items.is_array()) return out;
    for (const auto& entry : items) {
        const json& wrap = at(entry, "item");
        const json& d = at(wrap, "data");
        if (!d.is_object()) continue;
        json copy;
        const json* src = &d;
        if (str(d, "uri").empty() && str(wrap, "_uri").rfind("spotify:show:", 0) == 0) {   // the uri on the wrapper only
            copy = d;
            copy["uri"] = str(wrap, "_uri");
            src = &copy;
        }
        PodcastShow s = parseShow(*src);
        if (!s.id.empty()) out.push_back(std::move(s));
    }
    return out;
}

std::vector<PodcastShow> Api::libraryShows(const CT& ct) {
    std::vector<PodcastShow> out;
    std::unordered_set<std::string> seen;
    // The web player's filter id for shows ("Podcasts & Shows"). Should Spotify rename it (libraryV3 then answers
    // LibraryInvalidFilterIdError), the whole library is walked instead and its shows kept.
    bool filtered = true;
    for (int offset = 0, page = 0; page < 20; ++page) {
        json vars = libraryVariables("Podcasts & Shows", offset);
        if (!filtered) vars["filters"] = json::array();
        json data;
        try {
            data = query("libraryV3", vars, ct);
        } catch (const std::exception& e) {
            if (page == 0) throw;
            ST_LOG_WARN("spotify", "libraryV3 shows page at {} failed: {}", offset, e.what());
            break;
        }
        const json& lib = at(at(data, "me"), "libraryV3");
        if (filtered && str(lib, "__typename") == "LibraryInvalidFilterIdError") {
            ST_LOG_WARN("spotify", "libraryV3: the shows filter was refused ({}); walking the whole library",
                        str(lib, "invalidFilterId"));
            filtered = false;
            offset = 0;
            page = -1;
            continue;
        }
        int total = 0;
        for (auto& s : parseLibraryShows(data, &total))
            if (seen.insert(s.id).second) out.push_back(std::move(s));
        const json& items = at(lib, "items");
        if (!items.is_array() || items.empty()) break;
        offset += static_cast<int>(items.size());
        if (offset >= total) break;
    }
    ST_LOG_INFO("spotify", "library shows: {}{}", out.size(), filtered ? "" : " (unfiltered walk)");
    return out;
}

PodcastShow Api::show(const std::string& uri, const CT& ct) {
    if (uri.rfind("spotify:show:", 0) != 0) throw ApiError(0, "Spotify show: invalid uri " + uri);
    const json vars{{"uri", uri}, {"includeContentCapabilityTrait", false}, {"includeEpisodeContentRatingsV2", false}};
    const json data = query("queryShowMetadataV2", vars, ct);
    PodcastShow s = parseShow(at(data, "podcastUnionV2"));
    if (s.id.empty()) throw ApiError(404, "Spotify show not found: " + uri);
    return s;
}

// ---- Profiles (spclient user-profile-view/v3, JSON) ----------------------------------------------------------------
//   /profile/<username>?playlist_limit=0&artist_limit=0&episode_limit=0 -> {uri, name, image_url, followers_count,
//                                                                          following_count, is_verified, ...}
//   /profile/<username>/playlists?offset&limit -> {public_playlists:[{uri, name, image_url, followers_count,
//                                                  owner_name, owner_uri}], total_public_playlists_count}
// (the web player asks for the protobuf form of the same messages). The total is an estimate (1519 on the first page,
// 1515 on the second), and rows Spotify won't show are dropped after paging: see parseProfilePlaylists.
namespace {

std::string percentDecode(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2])));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string usernameOf(const std::string& userUri) {
    const std::string raw = userUri.rfind("spotify:user:", 0) == 0 ? userUri.substr(13) : userUri;
    return percentDecode(raw);
}

// image_url is an https URL, or a spotify:image:<hex> / spotify:mosaic:<hex>:<hex>... URI (playlist mosaics).
std::vector<Image> imageFromUrl(const std::string& u) {
    if (u.rfind("https://", 0) == 0) return {Image{u, 0, 0}};
    if (u.rfind("spotify:image:", 0) == 0) return {Image{"https://i.scdn.co/image/" + u.substr(14), 0, 0}};
    if (u.rfind("spotify:mosaic:", 0) == 0) {
        std::string ids = u.substr(15);
        std::erase(ids, ':');
        return {Image{"https://mosaic.scdn.co/640/" + ids, 640, 640}, Image{"https://mosaic.scdn.co/300/" + ids, 300, 300}};
    }
    return {};
}

int64_t integer64(const json& j, const char* key, int64_t def) {
    const json& v = at(j, key);
    return v.is_number_integer() ? v.get<int64_t>() : def;
}

} // namespace

Profile Api::parseProfile(const json& j) {
    Profile p;
    p.id = str(j, "uri");
    p.name = str(j, "name");
    p.images = imageFromUrl(str(j, "image_url"));
    p.followers = integer64(j, "followers_count", -1);
    p.publicPlaylists = static_cast<int>(integer64(j, "total_public_playlists_count", -1));
    if (p.name.empty() && p.id.rfind("spotify:user:", 0) == 0) p.name = usernameOf(p.id);
    return p;
}

ProfilePlaylists Api::parseProfilePlaylists(const json& j, int offset, int limit) {
    ProfilePlaylists out;
    out.total = integer(j, "total_public_playlists_count");
    const json& items = at(j, "public_playlists");
    int raw = 0;
    if (items.is_array()) {
        raw = static_cast<int>(items.size());
        for (const auto& it : items) {
            Playlist p;
            p.id = str(it, "uri");
            if (p.id.rfind("spotify:playlist:", 0) != 0) continue;
            p.name = str(it, "name");
            p.images = imageFromUrl(str(it, "image_url"));
            p.ownerName = str(it, "owner_name");
            const std::string owner = str(it, "owner_uri");
            if (owner.rfind("spotify:user:", 0) == 0) p.ownerId = usernameOf(owner);
            p.countKnown = false;
            out.playlists.push_back(std::move(p));
        }
    }
    // A page covers `limit` positions even when it holds fewer rows (offset 20 limit 20 -> 16 rows; offset 36 repeats
    // three of them). No total: on until a page comes back empty.
    if (raw > 0 && (out.total <= 0 || offset + limit < out.total)) out.nextOffset = offset + limit;
    return out;
}

Profile Api::profile(const std::string& userUri, const CT& ct) {
    const std::string user = usernameOf(userUri);
    if (user.empty()) throw ApiError(0, "Spotify profile: no username");
    const std::string url = "https://spclient.wg.spotify.com/user-profile-view/v3/profile/" + http::urlEncode(user) +
                            "?playlist_limit=0&artist_limit=0&episode_limit=0&market=from_token";
    Profile p = parseProfile(spclient("GET", url, nullptr, ct, 404));
    if (p.id.empty()) p.id = "spotify:user:" + http::urlEncode(user);
    return p;
}

ProfilePlaylists Api::profilePlaylists(const std::string& userUri, int offset, int limit, const CT& ct) {
    const std::string user = usernameOf(userUri);
    if (user.empty()) throw ApiError(0, "Spotify profile: no username");
    const std::string url = "https://spclient.wg.spotify.com/user-profile-view/v3/profile/" + http::urlEncode(user) +
                            "/playlists?offset=" + std::to_string(offset) + "&limit=" + std::to_string(limit) +
                            "&market=from_token";
    return parseProfilePlaylists(spclient("GET", url, nullptr, ct, 404), offset, limit);
}

ArtistPage Api::artistPage(const std::string& uri, const CT& ct) {
    // preReleaseV2: the announced release (countdown page), when the artist has one (spotify/Concerts.cpp).
    const json vars{{"uri", uri}, {"locale", ""}, {"preReleaseV2", true}};
    const json data = query("queryArtistOverview", vars, ct);
    if (str(at(data, "artistUnion"), "__typename") == "NotFound") throw ApiError(404, "artist not found");
    ArtistPage page = parseArtistOverview(data);
    if (page.artist.id.empty()) page.artist.id = uri;
    return page;
}

// ---- Home feed (personalized shelves) -----------------------------------------------------------------------
// Response shape (2026-09): data.home.sectionContainer.sections.items[] of
//   { uri, data:{ __typename:"HomeGenericSectionData"|"HomeRecentlyPlayedSectionData"|"HomeShortsSectionData"...,
//                 title:{transformedLabel}, subtitle:{transformedLabel} },
//     sectionItems:{ totalCount, items:[ { uri, content:{ __typename:"PlaylistResponseWrapper"|..., data:{...} } } ] } }
namespace {

// IANA zone of this PC ("Europe/Istanbul"): Spotify picks the daily/"today" shelves by it. MSVC resolves the
// Windows zone through the OS ICU; fall back to Istanbul (the app's audience) when that is unavailable.
std::string localTimeZone() {
    static const std::string zone = [] {
#ifdef __ANDROID__
        // No time zone database in the NDK's libc++: the system's zone setting.
        char zone[PROP_VALUE_MAX] = {};
        if (__system_property_get("persist.sys.timezone", zone) > 0) return std::string(zone);
#elif defined(__APPLE__)
        // libc++ on macOS has no time zone database: /etc/localtime links to .../zoneinfo/<IANA name>.
        std::error_code ec;
        const std::string target = std::filesystem::read_symlink("/etc/localtime", ec).string();
        if (const size_t at = target.find("zoneinfo/"); !ec && at != std::string::npos) return target.substr(at + 9);
#else
        try {
            if (const auto* z = std::chrono::current_zone()) return std::string(z->name());
        } catch (...) {
        }
#endif
        return std::string("Europe/Istanbul");
    }();
    return zone;
}

void appendUtf8(std::string& out, unsigned long cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// Playlist descriptions carry HTML (<a href="spotify:artist:...">Name</a>, &amp;, &#x27;). Cards want one plain line.
std::string plainText(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    for (size_t i = 0; i < html.size();) {
        const char ch = html[i];
        if (ch == '<') {
            const size_t end = html.find('>', i);
            if (end != std::string::npos) {
                i = end + 1;
                continue;
            }   // an unmatched '<' ("Duman <3") is literal text, not a tag
        }
        if (ch == '&') {
            const size_t end = html.find(';', i);
            if (end != std::string::npos && end - i >= 2 && end - i <= 10) {
                const std::string ent = html.substr(i + 1, end - i - 1);
                std::string rep;
                if (ent == "amp") rep = "&";
                else if (ent == "quot") rep = "\"";
                else if (ent == "apos") rep = "'";
                else if (ent == "lt") rep = "<";
                else if (ent == "gt") rep = ">";
                else if (ent == "nbsp") rep = " ";
                else if (ent.size() > 1 && ent[0] == '#') {
                    try {
                        const bool hex = ent[1] == 'x' || ent[1] == 'X';
                        const std::string digits = ent.substr(hex ? 2 : 1);
                        size_t used = 0;
                        const unsigned long cp = std::stoul(digits, &used, hex ? 16 : 10);
                        if (used == digits.size()) appendUtf8(rep, cp);
                    } catch (...) {
                    }
                }
                if (!rep.empty()) {
                    out += rep;
                    i = end + 1;
                    continue;
                }
            }
        }
        out.push_back(ch);
        ++i;
    }
    // Collapse runs of whitespace (descriptions contain newlines) and trim.
    std::string clean;
    clean.reserve(out.size());
    bool space = false;
    for (const char ch : out) {
        if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') {
            space = !clean.empty();
            continue;
        }
        if (space) clean.push_back(' ');
        space = false;
        clean.push_back(ch);
    }
    return clean;
}

size_t utf8Length(const std::string& s) {
    size_t n = 0;
    for (const char ch : s)
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++n;
    return n;
}

// {transformedLabel|text} or a plain string. A template-only base text ("Made For {0}") is useless alone.
std::string labelText(const json& j) {
    if (j.is_string()) return j.get<std::string>();
    std::string s = str(j, "transformedLabel");
    if (s.empty()) s = str(j, "text");
    if (s.empty()) {
        s = str(j, "translatedBaseText");
        if (s.find('{') != std::string::npos) s.clear();
    }
    return s;
}

// Liked Songs shows up in the home feed as an untyped "spotify:user:<name|@>:collection" entry.
bool isLikedSongsUri(const std::string& uri) {
    if (uri == Api::kLikedSongsUri) return true;
    constexpr std::string_view user = "spotify:user:", tail = ":collection";
    return uri.size() > user.size() + tail.size() && uri.rfind(user, 0) == 0 &&
           uri.compare(uri.size() - tail.size(), tail.size(), tail) == 0;
}

std::string artistNames(const std::vector<ArtistRef>& artists, size_t max = 2) {
    std::string s;
    for (size_t i = 0; i < artists.size() && i < max; ++i) s += (i ? ", " : "") + artists[i].name;
    return s;
}

// One section item -> card. Returns false for content the app can't show (podcasts, episodes, shows,
// audiobooks, unavailable/restricted entries, unknown types).
bool homeCard(const json& item, CardItem& out) {
    using Kind = CardItem::Kind;
    const json& content = at(item, "content");
    const json& d = at(content, "data");
    std::string uri = str(item, "uri");
    if (uri.empty()) uri = str(content, "uri");
    std::string tn = d.is_object() ? str(d, "__typename") : std::string{};
    if (tn.empty() && d.is_object()) {   // fall back to the wrapper: "PlaylistResponseWrapper" -> "Playlist"
        tn = str(content, "__typename");
        const size_t w = tn.find("ResponseWrapper");
        tn = w == std::string::npos ? std::string{} : tn.substr(0, w);
    }

    if (isLikedSongsUri(uri) || isLikedSongsUri(str(d, "uri"))) {
        out.kind = Kind::Playlist;
        out.id = Api::kLikedSongsUri;
        out.title = toUtf8(tr(L"Beğenilen Şarkılar"));
        if (d.is_object()) out.images = imagesFrom(at(at(d, "image"), "sources"));
        out.subtitle = toUtf8(tr(L"Çalma listesi"));
        return true;
    }
    if (tn == "Playlist") {
        const Playlist p = playlistFrom(d);
        out.kind = Kind::Playlist;
        out.id = p.id.empty() ? uri : p.id;
        out.title = p.name;
        out.images = p.images;
        out.subtitle = plainText(p.description);
        if (out.subtitle.empty()) out.subtitle = str(at(at(d, "ownerV2"), "data"), "name");
    } else if (tn == "Album") {
        const Album a = albumFrom(d, false);
        out.kind = Kind::Album;
        out.id = a.id.empty() ? uri : a.id;
        out.title = a.name;
        out.images = a.images;
        out.subtitle = artistNames(a.artists);
        out.artists = a.artists;
    } else if (tn == "Artist") {
        const Artist ar = artistFrom(d);
        out.kind = Kind::Artist;
        out.id = ar.id.empty() ? uri : ar.id;
        out.title = ar.name;
        out.images = ar.images;
        out.subtitle = toUtf8(tr(L"Sanatçı"));
    } else if (tn == "Track") {
        Track t = trackFrom(d);
        if (t.id.empty()) t.id = uri;
        out.kind = Kind::Track;
        out.id = t.id;
        out.title = t.name;
        out.images = t.album.images;
        out.subtitle = t.artistLine();
        out.track = std::move(t);
    } else {
        return false;   // Episode, Podcast/Show, Audiobook, NotFound, RestrictedContent, UnknownType...
    }
    return !out.id.empty() && !out.title.empty() && out.id.rfind("spotify:", 0) == 0;
}

} // namespace

json Api::homeData(int sectionItemsLimit, const CT& ct) {
    // Variables exactly as the web player (web-player.da8b87c8.js) sends them: homeEndUserIntegration is a
    // required enum (HomeEndUserIntegration!) — omitting it 400s; sp_t (the anonymous device cookie) may be empty
    // for a logged-in user; facet "" = the default (all) chip; includeEpisodeContentRatingsV2 is a feature flag.
    const json vars{
        {"homeEndUserIntegration", "INTEGRATION_WEB_PLAYER"},
        {"timeZone", localTimeZone()},
        {"sp_t", ""},
        {"facet", ""},
        {"sectionItemsLimit", sectionItemsLimit},
        {"includeEpisodeContentRatingsV2", false},
    };
    // Shelf titles in the UI language ("Berkay İçin Derlendi" / "Made For Berkay"), English as the fallback.
    const std::string lang = toUtf8(i18n::localeName());
    const std::string acceptLanguage = lang + "," + i18n::code() + ";q=0.9,en;q=0.5";
    return query("home", vars, ct, acceptLanguage.c_str());
}

std::vector<Shelf> Api::parseHome(const json& data) {
    std::vector<Shelf> out;
    const json& sections = at(at(at(at(data, "home"), "sectionContainer"), "sections"), "items");
    if (!sections.is_array()) return out;
    for (const auto& s : sections) {
        const json& sd = at(s, "data");
        Shelf shelf;
        shelf.id = str(s, "uri");   // "spotify:section:...": the Home layout keeps its place by it (app/HomeLayout)
        shelf.title = labelText(at(sd, "title"));
        // The untitled "shorts" grid only repeats "Jump back in" / "Recently played" items.
        if (shelf.title.empty()) continue;
        const std::string sub = labelText(at(sd, "subtitle"));
        if (utf8Length(sub) <= 26) shelf.label = sub;   // longer blurbs overflow the mono header label
        std::unordered_set<std::string> seen;
        const json& items = at(at(s, "sectionItems"), "items");
        if (items.is_array())
            for (const auto& it : items) {
                CardItem card;
                if (homeCard(it, card) && seen.insert(card.id).second) shelf.items.push_back(std::move(card));
            }
        if (!shelf.items.empty()) out.push_back(std::move(shelf));
    }
    return out;
}

std::vector<Shelf> Api::home(const CT& ct) {
    const json data = homeData(10, ct);
    std::vector<Shelf> shelves = parseHome(data);

    // Once per process: a compact shape summary (section / item typenames) so schema drift is visible in the log.
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        std::string summary;
        const json& sections = at(at(at(at(data, "home"), "sectionContainer"), "sections"), "items");
        if (sections.is_array())
            for (const auto& s : sections) {
                std::map<std::string, int> kinds;
                const json& items = at(at(s, "sectionItems"), "items");
                if (items.is_array())
                    for (const auto& it : items) {
                        const json& c = at(it, "content");
                        std::string k = str(at(c, "data"), "__typename");
                        ++kinds[k.empty() ? str(c, "__typename") : k];
                    }
                summary += "\n  " + str(at(s, "data"), "__typename") + " \"" + labelText(at(at(s, "data"), "title")) + "\":";
                for (const auto& [k, n] : kinds) summary += " " + k + "=" + std::to_string(n);
            }
        ST_LOG_INFO("spotify", "home: {} shelves from {} sections{}", shelves.size(),
                    sections.is_array() ? sections.size() : 0, summary);
        const std::string raw = data.dump();
        ST_LOG_DEBUG("spotify", "home raw (truncated): {}", raw.substr(0, std::min<size_t>(raw.size(), 1500)));
    }
    return shelves;
}

// ---- Radio (spclient inspiredby-mix) ---------------------------------------------------------------------
// The web player's "Go to song radio" / "Go to artist radio": seed_to_playlist returns
// {"mediaItems":[{"uri":"spotify:playlist:37i9dQZF1E..."}]}; the playlist itself is a normal fetchPlaylist.
std::string Api::radioPlaylist(const std::string& seedUri, const CT& ct) {
    // Sent as-is like the web player does (base62 ids and colons only).
    if (seedUri.rfind("spotify:", 0) != 0 ||
        seedUri.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:") != std::string::npos)
        throw ApiError(0, "Spotify radio: invalid seed " + seedUri);
    const std::string url =
        "https://spclient.wg.spotify.com/inspiredby-mix/v2/seed_to_playlist/" + seedUri + "?response-format=json";
    const json j = spclient("GET", url, nullptr, ct);
    for (const auto& m : at(j, "mediaItems")) {
        const std::string uri = str(m, "uri");
        if (uri.rfind("spotify:playlist:", 0) == 0) return uri;
    }
    return {};
}

// ---- Track metadata (spclient metadata/4) ------------------------------------------------------------------
// The web player has no Pathfinder query for a lone track in its main bundle; the metadata service answers with the
// track message as JSON: {gid, name, artist:[{gid,name}], album:{gid, name, artist, cover_group:{image:[{file_id,
// size, width, height}]}}, duration, number, explicit, ...}. Field names are accepted in snake_case and camelCase.

namespace {
constexpr std::string_view kBase62 = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";

const json& field(const json& j, const char* snake, const char* camel) {
    const json& v = at(j, snake);
    return v.is_null() ? at(j, camel) : v;
}

std::string uriFromGid(const json& j, const char* kind) {
    const std::string id = idFromGid(str(j, "gid"));
    return id.empty() ? std::string{} : std::string("spotify:") + kind + ":" + id;
}
} // namespace

std::string gidFromId(std::string_view base62) {
    if (base62.size() != 22) return {};
    uint8_t n[16] = {};
    for (char c : base62) {
        const size_t digit = kBase62.find(c);
        if (digit == std::string_view::npos) return {};
        unsigned carry = static_cast<unsigned>(digit);
        for (int i = 15; i >= 0; --i) {
            const unsigned v = n[i] * 62u + carry;
            n[i] = static_cast<uint8_t>(v & 0xFF);
            carry = v >> 8;
        }
        if (carry) return {};   // more than 128 bits
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (uint8_t b : n) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 15]);
    }
    return out;
}

std::string idFromGid(std::string_view hexGid) {
    if (hexGid.size() != 32) return {};
    uint8_t n[16] = {};
    for (size_t i = 0; i < 32; ++i) {
        const char c = hexGid[i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return {};
        n[i / 2] = static_cast<uint8_t>(n[i / 2] << 4 | v);
    }
    std::string out(22, '0');
    for (int pos = 21; pos >= 0; --pos) {
        unsigned rem = 0;
        for (auto& b : n) {
            const unsigned cur = rem << 8 | b;
            b = static_cast<uint8_t>(cur / 62);
            rem = cur % 62;
        }
        out[static_cast<size_t>(pos)] = kBase62[rem];
    }
    return out;
}

Track Api::parseTrackMetadata(const json& j) {
    Track t;
    t.id = uriFromGid(j, "track");
    if (t.id.empty()) return t;
    t.name = str(j, "name");
    t.durationMs = integer(j, "duration");
    t.trackNumber = integer(j, "number");
    if (at(j, "explicit").is_boolean()) t.explicitContent = at(j, "explicit").get<bool>();
    auto artists = [](const json& arr) {
        std::vector<ArtistRef> out;
        if (arr.is_array())
            for (const auto& a : arr)
                if (!str(a, "name").empty()) out.push_back({uriFromGid(a, "artist"), str(a, "name")});
        return out;
    };
    t.artists = artists(at(j, "artist"));
    const json& al = at(j, "album");
    if (al.is_object()) {
        t.album.id = uriFromGid(al, "album");
        t.album.name = str(al, "name");
        const json& images = at(field(al, "cover_group", "coverGroup"), "image");
        if (images.is_array())
            for (const auto& im : images) {
                std::string hexId = str(im, "file_id");
                if (hexId.empty()) hexId = str(im, "fileId");
                if (hexId.empty()) continue;
                for (char& c : hexId) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                Image img;
                img.url = "https://i.scdn.co/image/" + hexId;
                img.width = integer(im, "width");
                img.height = integer(im, "height");
                t.album.images.push_back(std::move(img));
            }
        if (t.artists.empty()) t.artists = artists(at(al, "artist"));
    }
    return t;
}

Track Api::track(const std::string& uri, const CT& ct) {
    const std::string id = uri.rfind("spotify:track:", 0) == 0 ? uri.substr(14) : uri;
    const std::string gid = gidFromId(id);
    if (gid.empty()) throw ApiError(0, "Spotify track: invalid id " + uri);
    const json j = spclient("GET", "https://spclient.wg.spotify.com/metadata/4/track/" + gid + "?market=from_token",
                            nullptr, ct);
    Track t = parseTrackMetadata(j);
    if (t.id.empty() || t.name.empty()) throw ApiError(404, "Spotify track not found: " + uri);
    return t;
}

// ---- Lyrics (spclient color-lyrics) ---------------------------------------------------------------------
// What the web player's lyrics view loads: {"lyrics":{"syncType":"LINE_SYNCED","lines":[{"startTimeMs":"960",
// "words":"...","syllables":[],"endTimeMs":"0"}...],"provider":"MusixMatch","language":"tr","alternatives":[{"language":
// "en","lines":["...", one per line]}],...},"colors":{...}}. 404 = no lyrics.
std::string Api::trackLyrics(const std::string& trackId, const CT& ct, const std::string& language) {
    std::string id = trackId;
    if (const auto colon = id.rfind(':'); colon != std::string::npos) id = id.substr(colon + 1);
    if (id.empty() || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos)
        throw ApiError(0, "Spotify lyrics: invalid track id " + trackId);
    const std::string url = "https://spclient.wg.spotify.com/color-lyrics/v2/track/" + id +
                            "?format=json&vocalRemoval=false&market=from_token";
    try {
        const std::string acceptLanguage = language.empty() ? std::string() : language + ",en;q=0.5";
        const json j = spclient("GET", url, nullptr, ct, 404, acceptLanguage.c_str());
        return j.is_null() ? std::string() : j.dump();
    } catch (const ApiError& e) {
        if (e.status == 404) return {};
        throw;
    }
}

// ---- Artist overview (queryArtistOverview) ------------------------------------------------------------------
// data.artistUnion (2026-11): profile {name, biography {text}, externalLinks {items [{name, url}]}, pinnedItem {type,
// uri, title, subtitle, comment, itemV2 {data}, thumbnailImage {data {sources}}}}, visuals {avatarImage, gallery},
// headerImage {data {sources [{url, maxWidth, maxHeight}]}}, stats {monthlyListeners, followers, worldRank, topCities},
// onPlatformReputationTrait {verification {isVerified}}, discography {latest, popularReleasesAlbums {items [release]},
// albums / singles / compilations {items [{releases {items [release]}}]}, topTracks {items [{track}]}},
// relatedContent {relatedArtists, appearsOn, featuringV2, discoveredOnV2}. A release's date is {year, month, day,
// precision} (or {isoString}).
namespace {

std::string releaseKind(const std::string& type) {
    if (type == "SINGLE") return "Single";
    if (type == "EP") return "EP";
    if (type == "COMPILATION") return "Compilation";
    if (type == "ALBUM") return "Album";
    return type;
}

// The release date as precise as the source gives it: "2026-06-26", "2026-06" or "2026".
std::string releaseDateOf(const json& date) {
    if (!date.is_object()) return {};
    const std::string precision = str(date, "precision");
    if (const std::string iso = str(date, "isoString"); iso.size() >= 10)
        return precision == "YEAR" ? iso.substr(0, 4) : precision == "MONTH" ? iso.substr(0, 7) : iso.substr(0, 10);
    const int y = integer(date, "year"), m = integer(date, "month"), d = integer(date, "day");
    if (y <= 0) return {};
    char buf[32];
    if (m >= 1 && m <= 12 && d >= 1 && d <= 31 && precision != "YEAR" && precision != "MONTH")
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", y, m, d);
    else if (m >= 1 && m <= 12 && precision != "YEAR")
        std::snprintf(buf, sizeof buf, "%04d-%02d", y, m);
    else
        std::snprintf(buf, sizeof buf, "%04d", y);
    return buf;
}

Album overviewRelease(const json& d, const ArtistRef& owner) {
    Album a = albumFrom(d, false);
    a.primaryType = releaseKind(a.primaryType);
    if (const std::string date = releaseDateOf(at(d, "date")); !date.empty()) a.firstReleaseDate = date;
    a.totalTracks = integer(at(d, "tracks"), "totalCount");
    if (a.artists.empty() && !owner.name.empty()) a.artists.push_back(owner);
    return a;
}

// A discography group: {items [{releases {items [release, its other editions...]}}]} (the first edition of each) or a
// flat {items [release]}. Returns the group's totalCount (0 when it has none).
int overviewReleases(const json& group, const ArtistRef& owner, std::vector<Album>& out) {
    const json& items = at(group, "items");
    if (!items.is_array()) return 0;
    auto add = [&](const json& d) {
        if (!d.is_object() || str(d, "uri").rfind("spotify:album:", 0) != 0) return;
        Album a = overviewRelease(d, owner);
        if (!a.name.empty() && std::none_of(out.begin(), out.end(), [&](const Album& x) { return x.id == a.id; }))
            out.push_back(std::move(a));
    };
    for (const auto& it : items) {
        const json& releases = at(at(it, "releases"), "items");
        if (releases.is_array()) {
            if (!releases.empty()) add(releases[0]);
        } else {
            add(it);
        }
    }
    return integer(group, "totalCount");
}

// The overview's first part of a group: its full size when there is more of it (else 0).
int moreThan(int total, size_t shown) { return total > static_cast<int>(shown) ? total : 0; }

// Image sources that carry maxWidth / maxHeight instead of width / height (header images).
std::vector<Image> sizedImages(const json& sources) {
    std::vector<Image> out = imagesFrom(sources);
    if (!sources.is_array()) return out;
    size_t k = 0;
    for (const auto& s : sources) {
        if (str(s, "url").empty()) continue;
        if (k < out.size() && out[k].width == 0) {
            out[k].width = integer(s, "maxWidth");
            out[k].height = integer(s, "maxHeight");
        }
        ++k;
    }
    return out;
}

// A biography as plain text: tags and entities out, one paragraph per line.
std::string biographyText(const std::string& raw) {
    std::string out;
    size_t start = 0;
    while (start <= raw.size()) {
        size_t end = raw.find('\n', start);
        if (end == std::string::npos) end = raw.size();
        if (const std::string para = plainText(raw.substr(start, end - start)); !para.empty()) {
            if (!out.empty()) out += '\n';
            out += para;
        }
        start = end + 1;
    }
    return out;
}

int64_t integer64(const json& j, const char* key) {
    const json& v = at(j, key);
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number()) return static_cast<int64_t>(v.get<double>());
    return 0;
}

} // namespace

ArtistPage Api::parseArtistOverview(const json& data) {
    const json& a = at(data, "artistUnion");
    ArtistPage page;
    if (!a.is_object()) return page;
    const json& profile = at(a, "profile");
    page.artist.id = str(a, "uri");
    page.artist.name = str(profile, "name");
    page.artist.images = imagesFrom(at(at(at(a, "visuals"), "avatarImage"), "sources"));
    const ArtistRef owner{page.artist.id, page.artist.name};

    // Facts and figures.
    const json& stats = at(a, "stats");
    page.monthlyListeners = integer64(stats, "monthlyListeners");
    page.followers = integer64(stats, "followers");
    page.worldRank = integer(stats, "worldRank");
    page.artist.listenCount = page.monthlyListeners;   // what older readers of artist.listenCount got
    if (const json& cities = at(at(stats, "topCities"), "items"); cities.is_array())
        for (const auto& c : cities) {
            CityListeners cl{str(c, "city"), str(c, "country"), integer64(c, "numberOfListeners")};
            if (!cl.city.empty()) page.topCities.push_back(std::move(cl));
        }
    const json& verified = at(at(at(a, "onPlatformReputationTrait"), "verification"), "isVerified");
    page.verified = verified.is_boolean() ? verified.get<bool>() : at(profile, "verified").is_boolean() && at(profile, "verified").get<bool>();

    // Pictures: the wide header (newer and older shapes) and the gallery (one image per photo, the largest source).
    page.banner = sizedImages(at(at(at(a, "headerImage"), "data"), "sources"));
    if (page.banner.empty()) page.banner = sizedImages(at(at(at(a, "visuals"), "headerImage"), "sources"));
    if (const json& gallery = at(at(at(a, "visuals"), "gallery"), "items"); gallery.is_array())
        for (const auto& g : gallery) {
            auto imgs = imagesFrom(at(g, "sources"));
            if (imgs.empty()) continue;
            page.gallery.push_back(*std::max_element(imgs.begin(), imgs.end(),
                                                     [](const Image& x, const Image& y) { return x.width < y.width; }));
        }

    // Biography and links.
    page.bio = biographyText(str(at(profile, "biography"), "text"));
    if (!page.bio.empty()) page.bioSource = "Spotify";
    if (const json& links = at(at(profile, "externalLinks"), "items"); links.is_array())
        for (const auto& l : links) {
            ArtistLink link{str(l, "name"), str(l, "url")};
            if (link.url.rfind("https://", 0) != 0 && link.url.rfind("http://", 0) != 0) continue;
            std::transform(link.kind.begin(), link.kind.end(), link.kind.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (link.kind.empty()) link.kind = "website";
            page.links.push_back(std::move(link));
        }

    // The pick: an album / playlist / track / artist pinned with a comment (concerts and the like are skipped).
    if (const json& pin = at(profile, "pinnedItem"); pin.is_object()) {
        const json& d = at(at(pin, "itemV2"), "data");
        const std::string uri = str(pin, "uri").empty() ? str(d, "uri") : str(pin, "uri");
        CardItem item;
        item.id = uri;
        item.title = str(pin, "title").empty() ? str(d, "name") : str(pin, "title");
        item.subtitle = str(pin, "subtitle");
        item.images = imagesFrom(at(at(d, "coverArt"), "sources"));
        if (item.images.empty()) {
            const json& imgs = at(at(d, "images"), "items");
            if (imgs.is_array() && !imgs.empty()) item.images = imagesFrom(at(imgs[0], "sources"));
        }
        if (item.images.empty()) item.images = imagesFrom(at(at(at(pin, "thumbnailImage"), "data"), "sources"));
        bool known = true;
        if (uri.rfind("spotify:album:", 0) == 0) item.kind = CardItem::Kind::Album;
        else if (uri.rfind("spotify:playlist:", 0) == 0) item.kind = CardItem::Kind::Playlist;
        else if (uri.rfind("spotify:artist:", 0) == 0) item.kind = CardItem::Kind::Artist;
        else if (uri.rfind("spotify:track:", 0) == 0) {
            item.kind = CardItem::Kind::Track;
            item.track = trackFrom(d);
            if (item.track.id.empty()) item.track.id = uri;
            if (item.track.name.empty()) item.track.name = item.title;
            if (item.track.artists.empty()) item.track.artists.push_back(owner);
        } else {
            known = false;
        }
        if (known && !item.title.empty()) page.pick = {std::move(item), str(pin, "comment")};
    }

    // Discography.
    const json& disc = at(a, "discography");
    if (const json& top = at(at(disc, "topTracks"), "items"); top.is_array())
        for (const auto& it : top) {
            const json& d = at(it, "track").is_object() ? at(it, "track") : at(it, "data");
            if (d.is_object() && !str(d, "uri").empty()) page.topTracks.push_back(trackFrom(d));
        }
    overviewReleases(at(disc, "popularReleasesAlbums"), owner, page.popular);
    page.albumsTotal = moreThan(overviewReleases(at(disc, "albums"), owner, page.albums), page.albums.size());
    page.singlesTotal = moreThan(overviewReleases(at(disc, "singles"), owner, page.singles), page.singles.size());
    page.otherTotal = moreThan(overviewReleases(at(disc, "compilations"), owner, page.other), page.other.size());
    if (const json& latest = at(disc, "latest"); latest.is_object() && !str(latest, "uri").empty())
        page.latest = overviewRelease(latest, owner);
    // An older answer without the grouped discography: its popular releases are the albums.
    if (page.albums.empty() && page.singles.empty() && page.other.empty())
        for (const auto& r : page.popular)
            (r.primaryType == "Single" || r.primaryType == "EP" ? page.singles : r.primaryType == "Compilation" ? page.other : page.albums)
                .push_back(r);

    // Related content.
    const json& related = at(a, "relatedContent");
    if (const json& artists = at(at(related, "relatedArtists"), "items"); artists.is_array())
        for (const auto& it : artists) {
            const json& d = at(it, "data").is_object() ? at(it, "data") : it;
            if (!str(d, "uri").empty()) page.similar.push_back(artistFrom(d));
        }
    page.appearsOnTotal = moreThan(overviewReleases(at(related, "appearsOn"), {}, page.appearsOn), page.appearsOn.size());
    for (const char* group : {"featuringV2", "discoveredOnV2"}) {
        const json& items = at(at(related, group), "items");
        if (!items.is_array()) continue;
        for (const auto& it : items) {
            const json& d = at(it, "data");
            if (str(d, "__typename") != "Playlist" || str(d, "uri").empty()) continue;   // GenericError entries
            Playlist p = playlistFrom(d);
            p.description = plainText(p.description);
            p.countKnown = false;
            if (std::none_of(page.playlists.begin(), page.playlists.end(), [&](const Playlist& x) { return x.id == p.id; }))
                page.playlists.push_back(std::move(p));
        }
    }

    // Concerts (goods.concerts) and an announced release (preReleaseV2): spotify/Concerts.cpp.
    page.concerts = parseOverviewConcerts(a, &page.concertsTotal);
    if (page.concertsTotal <= static_cast<int>(page.concerts.size())) page.concertsTotal = 0;
    page.upcoming = parseOverviewPreRelease(a, &page.upcomingAt);
    return page;
}

// data.artistUnion.discography.<albums|singles|compilations> (queryArtistDiscography*, variables {uri, offset, limit,
// order: "DATE_DESC"}) or data.artistUnion.relatedContent.appearsOn (queryArtistAppearsOn, {uri, offset, limit}), each
// {totalCount, items [{releases {items [the release, its other editions]}}]}.
std::vector<Album> Api::parseArtistReleasePage(const json& data, ReleaseGroup group, int* total) {
    const json& a = at(data, "artistUnion");
    const ArtistRef owner{str(a, "uri"), str(at(a, "profile"), "name")};
    const json& list = group == ReleaseGroup::AppearsOn ? at(at(a, "relatedContent"), "appearsOn")
                       : group == ReleaseGroup::Singles ? at(at(a, "discography"), "singles")
                       : group == ReleaseGroup::Albums  ? at(at(a, "discography"), "albums")
                                                        : at(at(a, "discography"), "compilations");
    std::vector<Album> out;
    const int n = overviewReleases(list, group == ReleaseGroup::AppearsOn ? ArtistRef{} : owner, out);
    if (total) *total = n;
    return out;
}

std::vector<Album> Api::artistReleases(const std::string& artistUri, ReleaseGroup group, int max, const CT& ct) {
    const char* op = group == ReleaseGroup::AppearsOn ? "queryArtistAppearsOn"
                     : group == ReleaseGroup::Singles ? "queryArtistDiscographySingles"
                     : group == ReleaseGroup::Albums  ? "queryArtistDiscographyAlbums"
                                                      : "queryArtistDiscographyCompilations";
    constexpr int kPage = 50;
    std::vector<Album> out;
    for (int offset = 0; offset < max; offset += kPage) {
        json vars{{"uri", artistUri}, {"offset", offset}, {"limit", kPage}};
        if (group != ReleaseGroup::AppearsOn) vars["order"] = "DATE_DESC";
        int total = 0;
        auto page = parseArtistReleasePage(query(op, vars, ct), group, &total);
        const bool last = page.empty() || offset + kPage >= total;
        for (auto& r : page)
            if (std::none_of(out.begin(), out.end(), [&](const Album& x) { return x.id == r.id; })) out.push_back(std::move(r));
        if (last) break;
    }
    if (static_cast<int>(out.size()) > max) out.resize(static_cast<size_t>(max));
    return out;
}

// ---- Credits (Pathfinder queryTrackCreditsGroupedModal; legacy spclient track-credits-view) -----------------------
// The web player's "Credits" dialog (xpui-root-dialogs chunk, 2026-11-26): {trackUri, contributorsLimit: 100,
// contributorsOffset: 0} -> data.trackUnion{__typename: "Track", name, artists, creditsTrait{contributors{items[{name,
// role, roleGroup{name}, uri | reference{uri, url}, aiAttribution}]}, sources{items[{name}]}}}. The dialog groups the
// items by roleGroup.name and merges one person's roles; so does Credits::add (by our own groups).

namespace {
std::string artistUriOf(const json& item) {
    std::string uri = str(item, "uri");
    if (uri.empty()) uri = str(at(item, "reference"), "uri");
    if (uri.empty()) uri = str(item, "creatorUri");
    return uri.rfind("spotify:artist:", 0) == 0 ? uri : std::string();
}
} // namespace

Credits Api::parseTrackCredits(const json& data) {
    Credits c;
    c.provider = "spotify";
    const json& trait = at(at(data, "trackUnion"), "creditsTrait");
    for (const auto& item : at(at(trait, "contributors"), "items")) {
        const std::string name = str(item, "name");
        if (name.empty()) continue;
        const std::string role = str(item, "role");
        const std::string group = str(at(item, "roleGroup"), "name");
        c.add(name, artistUriOf(item), role, roleGroup(role, group));
    }
    for (const auto& s : at(at(trait, "sources"), "items")) c.addSource(str(s, "name"));
    return c;
}

Credits Api::parseLegacyCredits(const json& j) {
    Credits c;
    c.provider = "spotify";
    for (const auto& rc : at(j, "roleCredits")) {
        const std::string title = str(rc, "roleTitle");
        for (const auto& a : at(rc, "artists")) {
            const std::string name = str(a, "name");
            if (name.empty()) continue;
            const std::string id = artistUriOf(a);
            bool any = false;
            for (const auto& sub : at(a, "subroles")) {
                if (!sub.is_string()) continue;
                const std::string role = sub.get<std::string>();
                c.add(name, id, role, roleGroup(role, title));
                any = true;
            }
            if (!any) c.add(name, id, {}, roleGroup({}, title));
        }
    }
    for (const auto& s : at(j, "sourceNames"))
        if (s.is_string()) c.addSource(s.get<std::string>());
    return c;
}

Credits Api::trackCredits(const std::string& trackUri, const CT& ct) {
    const std::string id = trackUri.rfind("spotify:track:", 0) == 0 ? trackUri.substr(14) : trackUri;
    if (id.empty() || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos)
        throw ApiError(0, "Spotify credits: invalid track id " + trackUri);
    try {
        return parseTrackCredits(query("queryTrackCreditsGroupedModal",
                                       json{{"trackUri", "spotify:track:" + id}, {"contributorsLimit", 100}, {"contributorsOffset", 0}},
                                       ct));
    } catch (const ApiError& e) {
        if (e.status == 401 || e.status == 429 || ct.isCancellationRequested()) throw;
        ST_LOG_INFO("spotify", "credits query failed ({}): asking the track-credits view", e.what());
        try {
            const json j = spclient("GET", "https://spclient.wg.spotify.com/track-credits-view/v0/experimental/" + id + "/credits",
                                    nullptr, ct, 404);
            return parseLegacyCredits(j);
        } catch (const ApiError&) {
            throw e;   // the query's failure is the one worth reporting
        }
    }
}

} // namespace st::spotify
