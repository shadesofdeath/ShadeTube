// Spotify's own Smart Shuffle: a playlist resolved through the "enhance" lens and the signals the web player sends for
// it (reset on turning it on, minus on "−"). Part of Api (SpotifyApi.h); the parsers are static so tests can feed them
// captured answers.
//
// What the web player (1.3.13, December 2026) does when Smart Shuffle is chosen in the shuffle menu:
//   1. connect-state set_options {shuffling_context: true, modes: {context_enhancement: "RECOMMENDATION"}} (Connect,
//      ShadeTube plays by itself and has no use for it);
//   2. POST playlist/v2/playlist/<id>/signals?spotify-apply-lenses=enhance {"emittedSignals":[{"identifier":"reset",
//      "data":"CgdlbmhhbmNl"}]}: a new set of picks;
//   3. update_context to context://spotify:playlist:<id>?spotify-apply-lenses=enhance, i.e. the context-resolve below.
// The answer: {"metadata":{"enhanced_context":"true",...},"pages":[{"tracks":[{"uri","uid","metadata":{"provider":
// "enhanced_recommendation","shuffle.distribution":"d(27.0)",...}}]}]}. Without the lens the same request returns the
// playlist alone; the lens works only as a query parameter. Lists of 649 items came as one page. Liked Songs
// (spotify:user:<u>:collection) answer 404 with the lens: the web player swaps them for the mirror playlist
// kLikedSongsMirror, which the server resolves to the token owner's Liked Songs (also for the signals).
#include "spotify/SpotifyApi.h"

#include "core/Log.h"
#include "core/ProxyProtocol.h"   // base64

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <string_view>
#include <unordered_set>

namespace st::spotify {
namespace {

using json = nlohmann::json;

constexpr const char* kSpclient = "https://spclient.wg.spotify.com";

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

// "d(49.0)" -> 49; anything else -> 0. Not strtod: GTK sets the user's locale, and "49.0" stops at the "." where the
// decimal separator is a comma.
int slotOf(const std::string& s) {
    if (s.size() < 4 || s.rfind("d(", 0) != 0 || s.back() != ')') return 0;
    const std::string_view num(s.data() + 2, s.size() - 3);
    int n = 0;
    const auto [end, ec] = std::from_chars(num.data(), num.data() + num.size(), n);
    const std::string_view rest(end, static_cast<size_t>(num.data() + num.size() - end));
    const bool fraction = rest.empty() || (rest[0] == '.' && rest.find_first_not_of("0123456789", 1) == std::string_view::npos);
    return ec == std::errc() && n >= 1 && fraction ? n : 0;
}

// The base62 id of a spotify:playlist: URI (it goes into a URL path). Throws for anything else.
std::string playlistId(const std::string& uri) {
    constexpr std::string_view prefix = "spotify:playlist:";
    const std::string id = uri.rfind(prefix, 0) == 0 ? uri.substr(prefix.size()) : std::string();
    const bool base62 = id.size() == 22 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    });
    if (!base62) throw ApiError(0, "Spotify smart shuffle: not a playlist " + uri);
    return id;
}

} // namespace

std::vector<Api::EnhancedItem> Api::parseEnhancedContext(const json& j) {
    std::vector<EnhancedItem> out;
    auto track = [&](const json& t) {
        EnhancedItem it;
        it.uri = str(t, "uri");
        if (it.uri.empty()) return;
        it.uid = str(t, "uid");
        const json& md = at(t, "metadata");
        it.recommended = str(md, "provider") == "enhanced_recommendation";
        it.slot = slotOf(str(md, "shuffle.distribution"));
        out.push_back(std::move(it));
    };
    const json& pages = at(j, "pages");
    if (pages.is_array())
        for (const auto& p : pages)
            if (at(p, "tracks").is_array())
                for (const auto& t : at(p, "tracks")) track(t);
    return out;
}

std::vector<Api::EnhancedItem> Api::enhancedPicks(const std::vector<EnhancedItem>& items) {
    std::vector<EnhancedItem> picks;
    std::unordered_set<std::string> seen;
    for (const auto& it : items)
        if (it.recommended && seen.insert(it.uri).second) picks.push_back(it);
    // Slots first, by slot; the rest keep the answer's order behind them.
    std::stable_sort(picks.begin(), picks.end(), [](const EnhancedItem& a, const EnhancedItem& b) {
        if ((a.slot > 0) != (b.slot > 0)) return a.slot > 0;
        return a.slot > 0 && a.slot < b.slot;
    });
    return picks;
}

std::vector<Api::EnhancedItem> Api::enhancedContext(const std::string& playlistUri, const CT& ct) {
    const std::string url = std::string(kSpclient) + "/context-resolve/v1/spotify:playlist:" + playlistId(playlistUri) +
                            "?spotify-apply-lenses=enhance";
    return parseEnhancedContext(spclient("GET", url, nullptr, ct, 404));
}

std::string Api::enhanceSignalData(const std::string& uid) {
    // protobuf SignalData {string lens_identifier = 1; string uri = 2; bytes item_id = 3; bytes additional_data = 4;}
    // (field numbers from the web player's encoder). The uid's hex digits are the item id's bytes.
    std::string bytes;
    if (uid.size() % 2 == 0 && uid.size() <= 64) {
        auto nibble = [](char c) {
            return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        };
        for (size_t i = 0; i < uid.size(); i += 2) {
            const int hi = nibble(uid[i]), lo = nibble(uid[i + 1]);
            if (hi < 0 || lo < 0) {
                bytes.clear();
                break;
            }
            bytes.push_back(static_cast<char>(hi << 4 | lo));
        }
    }
    constexpr std::string_view lens = "enhance";
    std::string pb;
    pb.push_back(0x0A);   // field 1, length-delimited
    pb.push_back(static_cast<char>(lens.size()));
    pb.append(lens);
    if (!bytes.empty()) {
        pb.push_back(0x1A);   // field 3, length-delimited (at most 32 bytes: one length byte)
        pb.push_back(static_cast<char>(bytes.size()));
        pb.append(bytes);
    }
    return proxy::base64(pb);
}

void Api::sendEnhanceSignal(const std::string& playlistUri, const std::string& identifier, const std::string& uid,
                            const CT& ct) {
    const std::string id = playlistId(playlistUri);
    const json body = {{"emittedSignals", json::array({json{{"identifier", identifier}, {"data", enhanceSignalData(uid)}}})}};
    spclient("POST", std::string(kSpclient) + "/playlist/v2/playlist/" + id + "/signals?spotify-apply-lenses=enhance",
             &body, ct);
}

} // namespace st::spotify
