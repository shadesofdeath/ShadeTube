#pragma once
// Spotube-style Spotify web-player token acquisition.
// Given the user's `sp_dc` cookie (captured by the WebView login), mint a short-lived Bearer access token
// that authorizes the internal Pathfinder GraphQL API. The request is signed with a TOTP whose secret
// ("nuance") is fetched at runtime (Spotify rotates it) with a baked-in fallback. See Totp.h.
#include <YoutubeExplode/Common/Cancellation.hpp>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace st::spotify {

using CT = YoutubeExplode::CancellationToken;

// A realistic desktop Chrome UA, reused for the token request and every GraphQL call.
inline constexpr const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/137.0.0.0 Safari/537.36";

struct TokenBundle {
    std::string accessToken;
    int64_t expiresAtMs = 0; // accessTokenExpirationTimestampMs (unix ms)
    bool anonymous = false;

    bool valid() const { return !accessToken.empty(); }
    // Treat as expired a minute early to avoid racing the boundary.
    bool expired(int64_t nowMs) const { return expiresAtMs != 0 && nowMs >= expiresAtMs - 60'000; }
};

// The rotating TOTP secret + its version, from the maintainers' gist (with a compiled-in fallback).
struct Nuance {
    int version = 0;
    std::string secret; // Base32
};

// Why no token could be had. `refused`: Spotify answered and turned the cookie down (HTTP 401 or an anonymous token: the
// sp_dc expired, was signed out elsewhere or is not one); only a new login helps. Otherwise it may pass (no network, a
// server error or rate limit, a TOTP secret not rotated in yet: HTTP 400): try again later. `status`: the token
// endpoint's HTTP status (0 = no answer, 200 = an anonymous token).
struct AuthError : std::runtime_error {
    bool refused = false;
    int status = 0;
    AuthError(const std::string& what, bool refused, int status = 0) : std::runtime_error(what), refused(refused), status(status) {}
};

// Blocking; call from a worker thread. Throws AuthError (or OperationCanceledException).
// Runs the full flow: nuance -> server-time -> TOTP -> GET /api/token. A rejected attempt (an HTTP 4xx, an anonymous
// token) is retried once with a cache-busted nuance when the gist has a newer secret (a freshly rotated one); no answer,
// a server error or a rate limit is not (another secret changes nothing). An HTTP 401 or an anonymous token with the
// newest secret is a refused cookie.
TokenBundle fetchAccessToken(const std::string& spDc, const CT& ct = {});
// The logged-out web player's token (no cookie, no account; `anonymous` set): Pathfinder answers it for public data
// (search, artist overviews, concerts). Same flow and retry; throws std::runtime_error on failure.
TokenBundle fetchAnonymousToken(const CT& ct = {});

// Exposed for tests / diagnostics.
Nuance fetchNuance(bool bustCache, const CT& ct);
int64_t fetchServerTimeSeconds(const CT& ct);
// One token request with this nuance, no retry; an anonymous token comes back as it is. Throws AuthError (never refused).
TokenBundle requestToken(const std::string& spDc, const Nuance& nuance, const CT& ct);

// The sp_dc value in what the user pasted (Ayarlar › "Ya da çerezle giriş yap", app/Accounts): the bare value,
// "sp_dc=<value>", a whole Cookie header ("…; sp_dc=<value>; …") or a cookies.txt line ("…<tab>sp_dc<tab><value>");
// spaces and quotes around it dropped. "" when there is none: shorter than 40 characters, or holding a character a
// cookie value can't (a space, a quote, a comma, a semicolon, a backslash, anything outside printable ASCII).
std::string parseSpDc(std::string_view pasted);

} // namespace st::spotify
