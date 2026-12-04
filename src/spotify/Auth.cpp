#include "spotify/Auth.h"

#include "core/Http.h"
#include "core/Log.h"
#include "spotify/Totp.h"

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace st::spotify {
namespace {

using json = nlohmann::json;

// Baked-in fallback secret, used if the gist can't be reached. Kept current from the maintainers' list.
constexpr int kFallbackNuanceVersion = 61;
constexpr const char* kFallbackNuanceSecret =
    "GM3TMMJTGYZTQNZVGM4DINJZHA4TGOBYGMZTCMRTGEYDSMJRHE4TEOBUG4YTCMRUGQ4DQOJUGQYTAMRRGA2TCMJSHE3TCMBY";

// The maintainers publish the rotating secret list here; we pick the entry with the highest version.
constexpr const char* kNuanceGist =
    "https://gist.githubusercontent.com/raw/22ed9c6ba463899e933427f7de1f0eef/nuances.json";

constexpr const char* kServerTimeUrl = "https://open.spotify.com/api/server-time";
constexpr const char* kTokenUrl = "https://open.spotify.com/api/token";

std::mutex g_nuanceMutex;
std::optional<Nuance> g_cachedNuance;

http::Headers browserHeaders() {
    return {
        {"User-Agent", kUserAgent},
        {"Accept", "application/json"},
        {"Referer", "https://open.spotify.com/"},
        {"App-Platform", "WebPlayer"},
    };
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

Nuance fetchNuance(bool bustCache, const CT& ct) {
    if (!bustCache) {
        std::lock_guard lock(g_nuanceMutex);
        if (g_cachedNuance) return *g_cachedNuance;
    }

    Nuance best{kFallbackNuanceVersion, kFallbackNuanceSecret};
    try {
        std::string url = kNuanceGist;
        if (bustCache) url += "?t=" + std::to_string(nowMs());
        const auto resp = http::get(url, {{"User-Agent", kUserAgent}, {"Accept", "application/json"}}, ct);
        if (resp.isSuccessStatusCode()) {
            const auto j = json::parse(resp.body, nullptr, false);
            if (j.is_array()) {
                int bestV = -1;
                for (const auto& e : j) {
                    const int v = e.value("v", -1);
                    const std::string s = e.value("s", std::string{});
                    if (v > bestV && !s.empty()) {
                        bestV = v;
                        best = Nuance{v, s};
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "nuance fetch failed ({}); using baked-in v{}", e.what(), kFallbackNuanceVersion);
    }

    std::lock_guard lock(g_nuanceMutex);
    g_cachedNuance = best;
    return best;
}

int64_t fetchServerTimeSeconds(const CT& ct) {
    try {
        const auto resp = http::get(kServerTimeUrl, browserHeaders(), ct);
        if (resp.isSuccessStatusCode()) {
            const auto j = json::parse(resp.body, nullptr, false);
            if (j.is_object() && j.contains("serverTime")) return j["serverTime"].get<int64_t>();
        }
    } catch (const std::exception& e) {
        ST_LOG_WARN("spotify", "server-time fetch failed ({}); using local clock", e.what());
    }
    return nowMs() / 1000;
}

// `spDc` empty: the logged-out web player's token (reason=init, no cookie).
TokenBundle requestToken(const std::string& spDc, const Nuance& nuance, const CT& ct) {
    const int64_t serverTime = fetchServerTimeSeconds(ct);
    const std::string code = totp(nuance.secret, serverTime);

    std::string url = kTokenUrl;
    url += spDc.empty() ? "?reason=init&productType=web-player" : "?reason=transport&productType=web-player";
    url += "&totp=" + code;
    url += "&totpServer=" + code;
    url += "&totpVer=" + std::to_string(nuance.version);

    auto headers = browserHeaders();
    if (!spDc.empty()) headers.emplace_back("Cookie", "sp_dc=" + spDc + ";");

    http::HttpResponse resp;
    try {
        resp = http::get(url, headers, ct);
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        throw AuthError(std::string("token request failed: ") + e.what(), false, 0);
    }
    if (!resp.isSuccessStatusCode())
        throw AuthError("token endpoint HTTP " + std::to_string(resp.statusCode), false, resp.statusCode);

    const auto j = json::parse(resp.body, nullptr, false);
    if (!j.is_object() || !j.contains("accessToken")) throw AuthError("token response missing accessToken", false, resp.statusCode);

    TokenBundle t;
    t.accessToken = j.value("accessToken", std::string{});
    t.expiresAtMs = j.value("accessTokenExpirationTimestampMs", int64_t{0});
    t.anonymous = j.value("isAnonymous", false);
    if (t.accessToken.empty()) throw AuthError("empty accessToken", false, resp.statusCode);
    return t;
}

TokenBundle fetchAnonymousToken(const CT& ct) {
    try {
        return requestToken({}, fetchNuance(false, ct), ct);
    } catch (const std::exception& e) {
        if (ct.isCancellationRequested()) throw;
        ST_LOG_WARN("spotify", "anonymous token attempt 1 failed ({}); retrying with fresh nuance", e.what());
        return requestToken({}, fetchNuance(true, ct), ct);
    }
}

TokenBundle fetchAccessToken(const std::string& spDc, const CT& ct) {
    if (spDc.empty()) throw AuthError("sp_dc cookie is empty", true);

    const Nuance first = fetchNuance(false, ct);
    std::string why = "anonymous token";
    int status = 200;
    try {
        TokenBundle t = requestToken(spDc, first, ct);
        if (!t.anonymous) return t;
    } catch (const AuthError& e) {
        // No answer, a server error or a rate limit: another secret changes nothing, and the next try comes later.
        if (e.status == 0 || e.status == 408 || e.status == 429 || e.status >= 500) throw;
        why = e.what();
        status = e.status;
    }
    // Rejected: a freshly rotated TOTP secret (HTTP 400, seen 2026-12-02 for a wrong one), or the cookie (HTTP 401 for a
    // made-up sp_dc, or an anonymous token). Once more with the gist's newest secret, if it is newer.
    const auto refusal = [](int s) { return s == 200 || s == 401; };   // 200: the anonymous token
    const Nuance fresh = fetchNuance(true, ct);
    if (fresh.version == first.version && fresh.secret == first.secret) {
        if (refusal(status)) throw AuthError("sp_dc rejected or expired (" + why + "), sign in again", true, status);
        throw AuthError(why, false, status);
    }
    ST_LOG_WARN("spotify", "token attempt 1 failed ({}); retrying with nuance v{}", why, fresh.version);
    try {
        TokenBundle t = requestToken(spDc, fresh, ct);
        if (t.anonymous) throw AuthError("sp_dc rejected or expired (anonymous token), sign in again", true, 200);
        return t;
    } catch (const AuthError& e) {
        if (e.refused || e.status != 401) throw;
        throw AuthError("sp_dc rejected or expired (" + std::string(e.what()) + "), sign in again", true, 401);
    }
}

std::string parseSpDc(std::string_view v) {
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    auto quote = [](char c) { return c == '"' || c == '\''; };
    while (!v.empty() && (space(v.front()) || quote(v.front()))) v.remove_prefix(1);
    while (!v.empty() && (space(v.back()) || quote(v.back()) || v.back() == ';')) v.remove_suffix(1);
    if (const size_t at = v.find("sp_dc"); at != std::string_view::npos) {
        // "sp_dc=<value>" in a header, "sp_dc<tab><value>" in cookies.txt: the value runs to the next separator.
        v.remove_prefix(at + 5);
        while (!v.empty() && (space(v.front()) || quote(v.front()) || v.front() == '=')) v.remove_prefix(1);
        size_t end = 0;
        while (end < v.size() && !space(v[end]) && !quote(v[end]) && v[end] != ';' && v[end] != ',') ++end;
        v = v.substr(0, end);
    }
    if (v.size() < 40) return {};
    for (const char c : v)
        if (c <= 0x20 || c >= 0x7f || quote(c) || c == ',' || c == ';' || c == '\\') return {};
    return std::string(v);
}

} // namespace st::spotify
