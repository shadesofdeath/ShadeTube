#pragma once
// Thin convenience layer over YoutubeExplode's IHttpClient (WinHTTP, gzip, HTTP/2, thread-safe).
// One shared transport for the whole app so WinHTTP can reuse TLS sessions/connections.
#include <YoutubeExplode/Http/HttpClient.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace st::http {

using YoutubeExplode::CancellationToken;
using YoutubeExplode::Http::Headers;
using YoutubeExplode::Http::HttpRequest;
using YoutubeExplode::Http::HttpResponse;

std::shared_ptr<YoutubeExplode::Http::IHttpClient> client();

// Dev / tests: SHADETUBE_OFFLINE=1 makes the shared transport (client(), getLimited(): YouTube, SponsorBlock, covers,
// Spotify, lyrics...) go through a proxy that refuses every connection, as if the PC were offline. The playback
// engine's own stream downloads and the other private WinHTTP sessions (backup servers, radio, podcasts, listen
// together) are not affected. Read once per process.
bool simulatedOffline();

HttpResponse send(HttpRequest request, const CancellationToken& ct = {});
HttpResponse get(std::string url, Headers headers = {}, const CancellationToken& ct = {});
HttpResponse postForm(std::string url, const std::vector<std::pair<std::string, std::string>>& form,
                      Headers headers = {}, const CancellationToken& ct = {});

std::string urlEncode(std::string_view s);
std::string formEncode(const std::vector<std::pair<std::string, std::string>>& form);

// Thrown for non-2xx responses by helpers that require success.
struct HttpError : std::runtime_error {
    int status;
    std::string body;
    HttpError(int s, std::string b, const std::string& what) : std::runtime_error(what), status(s), body(std::move(b)) {}
};

// ---- URLs from untrusted sources (internet-radio directory entries: anyone can submit a station) --------------------

// The host is this machine or its local network: "localhost", or an address that is loopback, private (RFC 1918, ULA),
// link-local, shared (CGNAT), multicast, unspecified or reserved. IP literals are read the way the system resolver reads
// them (IPv6 with or without brackets). With `resolve` a name counts by every address it resolves to (blocks: worker
// threads only); a name that does not resolve here is not local (the request itself then fails, or a proxy reaches it).
// With an HTTP / SOCKS5 proxy set (core/Proxy) nothing is resolved here (the proxy resolves names): the LAN's own names
// (proxy::isLocalName: no dot, .local, .lan...) count as local instead.
// Used so that such URLs cannot make the app send requests into the user's own network.
bool isLocalHost(std::string_view host, bool resolve = true);
bool isLocalUrl(std::string_view url, bool resolve = true);   // an http(s) URL whose host isLocalHost()
// An http(s) URL that may be fetched for an untrusted source: its host is not isLocalHost() (names resolved: worker
// threads only). The usual Limits::allowUrl.
bool publicUrl(std::string_view url);

// A Location header against the URL that answered it: absolute, scheme-relative ("//host/x"), absolute-path or
// relative (dot segments removed). "" for an empty reference.
std::string resolveUrl(const std::string& base, std::string_view ref);

// A URL getLimited() refused to send a request to (Limits::allowUrl said no).
struct RefusedUrl : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A GET that gives up early: at most `maxBytes` of (decompressed) body, `timeout` for the whole request (every
// redirect hop included), and only a response whose Content-Type `accept` takes (unset = any). Redirects are followed
// here, not by WinHTTP: at most kMaxRedirects, never from https to plain http (that 3xx comes back as it is), and each
// target must pass `allowUrl` (unset = any) before anything is sent to it, the first URL too: with publicUrl() neither
// the URL nor a redirect can make it a request into the user's own network. Worker threads only. Throws RefusedUrl for
// a URL `allowUrl` refuses, std::runtime_error when a limit is hit or the transfer fails, OperationCanceledException
// when `ct` fires; a non-2xx status comes back in the response (Content-Type is its only header).
struct Limits {
    size_t maxBytes = 0;
    std::chrono::milliseconds timeout{0};
    std::function<bool(std::string_view contentType)> accept;
    std::function<bool(const std::string& url)> allowUrl;
};
inline constexpr int kMaxRedirects = 10;
HttpResponse getLimited(const std::string& url, const Limits& limits, const CancellationToken& ct = {});

// The network changed (an address, an interface, internet access coming back). Linux: the os layer calls it from
// GNetworkMonitor's "network-changed"; connections pooled and names resolved on the old network are dropped, so the
// next requests start fresh instead of waiting for dead sockets. Windows: nothing to do (WinHTTP notices by itself).
// The Spotify session's retry is separate: spotify::Session::networkChanged(), from the app's NetworkWatch. Any thread.
void networkChanged();

// The app is quitting: the requests of core/Http that only read (GET / HEAD on the shared transport, getLimited) stop
// early with OperationCanceledException, so the pool's tasks end quickly - a name lookup in progress is no longer waited
// for, a transfer under way ends (Linux: at libcurl's next progress call, at most about a second; Windows: before its
// next step) and new ones fail at once. Requests that send something (POST, PUT, PATCH, DELETE) are left to finish:
// they may carry the user's changes. One-way; any thread. The modules' own transfers (streams, downloads, radio,
// podcasts) have their own cancellation.
void cancelAll();

#ifndef _WIN32
// Linux: a libcurl easy handle (CURL*) set up the way the shared transport's are, for modules with their own transfers
// (streams, downloads, radio, podcasts): the process-wide share (DNS cache, TLS sessions), no signals,
// http / https only (redirects too), the proxy's own CONNECT headers kept out of the header callback, and the app-wide
// proxy for `url` (core/Proxy::applyToCurl). The caller adds the method, headers, callbacks, timeouts, decoding
// (CURLOPT_ACCEPT_ENCODING) and redirects. SHADETUBE_OFFLINE is not applied (as with the private WinHTTP sessions on
// Windows). Any thread; call it again for a new URL on a reused handle.
void prepareCurl(void* curl, const std::string& url);

// Linux / macOS: YouTube's bot check ("Sign in to confirm you're not a bot") is per address, and on some networks it
// flags the IPv6 address and not the IPv4 one, or the other way round. Requests to YouTube's own hosts go over the
// address family set here (Any until a bot check makes the caller try another one; kept for the session, not saved).
// googlevideo stream URLs carry the address they were handed out to (ip=<addr> / .../ip/<addr>/...) and only play
// from it, so every transfer of such a URL goes over that address's family: a playing stream keeps working across a
// switch. Only direct transfers: through a proxy (core/Proxy::applyToCurl) the proxy decides the route. Any thread.
enum class IpFamily { Any, V4, V6 };
IpFamily youtubeFamily();
void setYoutubeFamily(IpFamily family);
const char* familyName(IpFamily family);       // "any" | "IPv4" | "IPv6"
// The family a googlevideo URL is bound to (its ip= / /ip/ part); Any when it names none.
IpFamily familyOfUrl(std::string_view url);
#endif

} // namespace st::http
