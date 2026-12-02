#pragma once
// Wire formats of the app-wide proxy (core/Proxy): SOCKS5 (RFC 1928, user name / password RFC 1929) and the HTTP
// heads the in-process bridge reads and writes (CONNECT, absolute-form requests). Pure functions on bytes, no sockets:
// tests/proxy checks them byte for byte.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace st::proxy {

// A host and port as a CONNECT or a SOCKS5 request names it. IPv6 literals are kept without brackets.
struct Target {
    std::string host;
    uint16_t port = 0;
    bool operator==(const Target&) const = default;
};

// "host:port", "[v6]:port", or "host" alone (then `defaultPort`; 0 = a port is required). No user info, no path.
std::optional<Target> parseAuthority(std::string_view s, uint16_t defaultPort = 0);
std::string authority(const Target& t);   // the reverse: brackets around IPv6 literals

// A host of this machine or its own network, judged without any DNS query: "localhost" / *.localhost, a name without
// a dot (WinHTTP's "<local>"), the private suffixes .local / .lan / .home.arpa / .internal / .localdomain, and IP
// literals that are loopback, private, link-local, CGNAT or reserved (http::isLocalHost on literals). With a proxy
// set, "Yerel adresleri atla" sends these directly; everything else goes to the proxy.
bool isLocalName(std::string_view host);

std::string base64(std::string_view data);

namespace socks5 {

using Bytes = std::vector<uint8_t>;

// Greeting: version 5 and the methods offered: "no authentication", plus "user name / password" when we have one.
Bytes greeting(bool offerPassword);
enum class Method { None, Password, Refused, Invalid };
Method method(uint8_t version, uint8_t chosen);   // the server's 2-byte answer
// RFC 1929 sub-negotiation; nullopt when the user name or the password is longer than 255 bytes (or the name empty).
std::optional<Bytes> passwordRequest(std::string_view user, std::string_view password);
bool passwordAccepted(uint8_t version, uint8_t status);   // status 0 = success (version 1, some servers say 5)
// CONNECT to the target: IP literals as addresses, names as a domain (ATYP 3), so the proxy resolves them ("socks5h":
// no DNS query on this PC). nullopt when the name is longer than 255 bytes or empty.
std::optional<Bytes> connectRequest(const Target& t);
// The reply's total length from its first five bytes (version, code, reserved, address type, first address byte); 0
// when they are not a SOCKS5 reply.
size_t replyLength(const uint8_t* head5);
// The reply code's meaning (English, for logs and the test's detail).
const char* replyText(uint8_t code);

} // namespace socks5

namespace head {

using Headers = std::vector<std::pair<std::string, std::string>>;

// A request ("CONNECT host:443 HTTP/1.1", "GET http://host/path HTTP/1.1") or a response ("HTTP/1.1 200 OK") head.
struct Head {
    std::string method, target, version;   // requests
    int status = 0;                         // responses
    std::string reason;
    Headers headers;
    std::optional<std::string> header(std::string_view name) const;   // the first one, case-insensitive
    bool upgrade() const;   // "Connection: upgrade" with an Upgrade header (WebSocket)
};

inline constexpr size_t kMaxHead = 32 * 1024;

// Bytes up to and including the empty line that ends the head; 0 = not complete yet.
size_t length(std::string_view buf);
std::optional<Head> parseRequest(std::string_view head);
std::optional<Head> parseResponse(std::string_view head);

// An absolute-form target ("http://host[:port]/path?query") split into the origin and the origin-form path.
struct Absolute {
    Target origin;
    std::string path;   // "/..." (never empty)
};
std::optional<Absolute> parseAbsolute(std::string_view target);

// CONNECT through an HTTP proxy, with "Proxy-Authorization: Basic" when a user is given.
std::string connectRequest(const Target& t, std::string_view user, std::string_view password);
// A plain-HTTP request passed on: to an HTTP proxy (`toProxy`: the absolute form, our Proxy-Authorization) or to the
// origin itself (origin form). Hop-by-hop headers (Connection, Proxy-Connection, Keep-Alive, Proxy-Authorization,
// TE, Trailer) are dropped and "Connection: close" added, so every connection carries one request; an Upgrade request
// (WebSocket) keeps its "Connection: Upgrade" instead.
std::string forwardRequest(const Head& h, bool toProxy, std::string_view user, std::string_view password);
// The response head passed back: its connection headers replaced by "Connection: close" (an upgrade's 101 unchanged).
std::string forwardResponse(const Head& h);
// What the bridge answers when it cannot reach the target: status, a one-line reason in X-ShadeTube-Proxy and the body.
std::string errorResponse(int status, std::string_view reason, std::string_view detail);

} // namespace head

} // namespace st::proxy
