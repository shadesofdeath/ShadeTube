#include "core/ProxyProtocol.h"

#include "core/Http.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#define InetPtonA inet_pton
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>

namespace st::proxy {

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}

std::string lowered(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

bool validHostChars(std::string_view h) {
    return !h.empty() && std::all_of(h.begin(), h.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_' || c == ':' || c == '%';
    });
}

std::optional<uint16_t> parsePort(std::string_view s) {
    unsigned v = 0;
    if (s.empty() || s.size() > 5) return std::nullopt;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || v == 0 || v > 65535) return std::nullopt;
    return static_cast<uint16_t>(v);
}

bool isIpv4(const std::string& h) {
    in_addr a{};
    return InetPtonA(AF_INET, h.c_str(), &a) == 1;
}

bool isIpv6(const std::string& h) {
    in6_addr a{};
    return InetPtonA(AF_INET6, h.c_str(), &a) == 1;
}

// Headers that describe one hop, never passed on.
bool hopByHop(std::string_view name) {
    for (const char* h : {"connection", "proxy-connection", "keep-alive", "proxy-authorization", "proxy-authenticate", "te",
                          "trailer"})
        if (iequals(name, h)) return true;
    return false;
}

void appendHeaders(std::string& out, const head::Headers& headers, bool keepUpgrade) {
    for (const auto& [k, v] : headers) {
        if (hopByHop(k) || (!keepUpgrade && iequals(k, "upgrade"))) continue;
        out += k;
        out += ": ";
        out += v;
        out += "\r\n";
    }
}

} // namespace

std::optional<Target> parseAuthority(std::string_view s, uint16_t defaultPort) {
    s = trim(s);
    if (s.empty() || s.find('@') != std::string_view::npos || s.find('/') != std::string_view::npos) return std::nullopt;
    Target t;
    std::string_view portText;
    if (s.front() == '[') {
        const size_t close = s.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        t.host = std::string(s.substr(1, close - 1));
        if (!isIpv6(t.host)) return std::nullopt;
        const std::string_view rest = s.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return std::nullopt;
            portText = rest.substr(1);
        }
    } else {
        const size_t colon = s.rfind(':');
        if (colon != std::string_view::npos && s.find(':') != colon) {   // several colons: a bare IPv6 literal
            t.host = std::string(s);
            if (!isIpv6(t.host)) return std::nullopt;
        } else if (colon != std::string_view::npos) {
            t.host = std::string(s.substr(0, colon));
            portText = s.substr(colon + 1);
        } else {
            t.host = std::string(s);
        }
        if (!validHostChars(t.host) || (t.host.find(':') != std::string::npos && !isIpv6(t.host))) return std::nullopt;
    }
    if (t.host.empty()) return std::nullopt;
    if (!portText.empty()) {
        const auto p = parsePort(portText);
        if (!p) return std::nullopt;
        t.port = *p;
    } else {
        if (!defaultPort) return std::nullopt;
        t.port = defaultPort;
    }
    return t;
}

std::string authority(const Target& t) {
    return t.host.find(':') != std::string::npos ? std::format("[{}]:{}", t.host, t.port) : std::format("{}:{}", t.host, t.port);
}

bool isLocalName(std::string_view hostIn) {
    std::string host = lowered(trim(hostIn));
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return false;
    if (isIpv4(host) || isIpv6(host) || host.find('%') != std::string::npos) return http::isLocalHost(host, false);
    if (host.find('.') == std::string::npos) return true;   // "localhost", "nas", "router": the LAN's own names
    for (const char* suffix : {".localhost", ".local", ".lan", ".home.arpa", ".internal", ".localdomain", ".home"})
        if (host.ends_with(suffix)) return true;
    return false;
}

std::string base64(std::string_view data) {
    static constexpr char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        const uint32_t v = (uint32_t(uint8_t(data[i])) << 16) | (uint32_t(uint8_t(data[i + 1])) << 8) | uint8_t(data[i + 2]);
        out += k[v >> 18];
        out += k[(v >> 12) & 63];
        out += k[(v >> 6) & 63];
        out += k[v & 63];
    }
    if (const size_t rest = data.size() - i) {
        uint32_t v = uint32_t(uint8_t(data[i])) << 16;
        if (rest == 2) v |= uint32_t(uint8_t(data[i + 1])) << 8;
        out += k[v >> 18];
        out += k[(v >> 12) & 63];
        out += rest == 2 ? k[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

// ---- SOCKS5 -----------------------------------------------------------------------------------------------------

namespace socks5 {

Bytes greeting(bool offerPassword) {
    if (offerPassword) return {0x05, 0x02, 0x00, 0x02};
    return {0x05, 0x01, 0x00};
}

Method method(uint8_t version, uint8_t chosen) {
    if (version != 0x05) return Method::Invalid;
    if (chosen == 0x00) return Method::None;
    if (chosen == 0x02) return Method::Password;
    if (chosen == 0xFF) return Method::Refused;
    return Method::Invalid;   // a method we did not offer (GSSAPI...)
}

std::optional<Bytes> passwordRequest(std::string_view user, std::string_view password) {
    if (user.empty() || user.size() > 255 || password.size() > 255) return std::nullopt;
    Bytes b{0x01, static_cast<uint8_t>(user.size())};
    b.insert(b.end(), user.begin(), user.end());
    b.push_back(static_cast<uint8_t>(password.size()));
    b.insert(b.end(), password.begin(), password.end());
    return b;
}

bool passwordAccepted(uint8_t version, uint8_t status) { return (version == 0x01 || version == 0x05) && status == 0x00; }

std::optional<Bytes> connectRequest(const Target& t) {
    if (t.host.empty() || t.port == 0) return std::nullopt;
    Bytes b{0x05, 0x01, 0x00};
    if (in_addr a4{}; InetPtonA(AF_INET, t.host.c_str(), &a4) == 1) {
        b.push_back(0x01);
        const auto* p = reinterpret_cast<const uint8_t*>(&a4);
        b.insert(b.end(), p, p + 4);
    } else if (in6_addr a6{}; InetPtonA(AF_INET6, t.host.c_str(), &a6) == 1) {
        b.push_back(0x04);
        const auto* p = reinterpret_cast<const uint8_t*>(&a6);
        b.insert(b.end(), p, p + 16);
    } else {
        if (t.host.size() > 255) return std::nullopt;
        b.push_back(0x03);
        b.push_back(static_cast<uint8_t>(t.host.size()));
        b.insert(b.end(), t.host.begin(), t.host.end());
    }
    b.push_back(static_cast<uint8_t>(t.port >> 8));
    b.push_back(static_cast<uint8_t>(t.port & 0xFF));
    return b;
}

size_t replyLength(const uint8_t* h) {
    if (h[0] != 0x05 || h[2] != 0x00) return 0;
    switch (h[3]) {
    case 0x01: return 4 + 4 + 2;
    case 0x04: return 4 + 16 + 2;
    case 0x03: return h[4] ? 4 + 1 + size_t(h[4]) + 2 : 0;
    default: return 0;
    }
}

const char* replyText(uint8_t code) {
    switch (code) {
    case 0x00: return "succeeded";
    case 0x01: return "general SOCKS server failure";
    case 0x02: return "connection not allowed by ruleset";
    case 0x03: return "network unreachable";
    case 0x04: return "host unreachable";
    case 0x05: return "connection refused";
    case 0x06: return "TTL expired";
    case 0x07: return "command not supported";
    case 0x08: return "address type not supported";
    default: return "unknown error";
    }
}

} // namespace socks5

// ---- HTTP heads -------------------------------------------------------------------------------------------------

namespace head {

std::optional<std::string> Head::header(std::string_view name) const {
    for (const auto& [k, v] : headers)
        if (iequals(k, name)) return v;
    return std::nullopt;
}

bool Head::upgrade() const {
    if (!header("upgrade")) return false;
    const auto c = header("connection");
    return c && lowered(*c).find("upgrade") != std::string::npos;
}

size_t length(std::string_view buf) {
    const size_t end = buf.find("\r\n\r\n");
    return end == std::string_view::npos ? 0 : end + 4;
}

namespace {

// The lines after the first one, until the empty line.
bool parseHeaders(std::string_view rest, Headers& out) {
    while (!rest.empty()) {
        const size_t eol = rest.find("\r\n");
        const std::string_view line = rest.substr(0, eol);
        rest = eol == std::string_view::npos ? std::string_view{} : rest.substr(eol + 2);
        if (line.empty()) break;
        if (line.front() == ' ' || line.front() == '\t') return false;   // obsolete line folding
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) return false;
        const std::string_view name = line.substr(0, colon);
        if (name.find_first_of(" \t") != std::string_view::npos) return false;
        out.emplace_back(std::string(name), std::string(trim(line.substr(colon + 1))));
    }
    return true;
}

} // namespace

std::optional<Head> parseRequest(std::string_view text) {
    const size_t eol = text.find("\r\n");
    if (eol == std::string_view::npos) return std::nullopt;
    const std::string_view first = text.substr(0, eol);
    const size_t a = first.find(' '), b = first.rfind(' ');
    if (a == std::string_view::npos || a == b) return std::nullopt;
    Head h;
    h.method = std::string(first.substr(0, a));
    h.target = std::string(first.substr(a + 1, b - a - 1));
    h.version = std::string(first.substr(b + 1));
    if (h.method.empty() || h.target.empty() || !h.version.starts_with("HTTP/1.")) return std::nullopt;
    if (h.target.find_first_of(" \t") != std::string::npos) return std::nullopt;
    if (!parseHeaders(text.substr(eol + 2), h.headers)) return std::nullopt;
    return h;
}

std::optional<Head> parseResponse(std::string_view text) {
    const size_t eol = text.find("\r\n");
    if (eol == std::string_view::npos) return std::nullopt;
    const std::string_view first = text.substr(0, eol);
    if (!first.starts_with("HTTP/1.") || first.size() < 12 || first[8] != ' ') return std::nullopt;
    Head h;
    h.version = std::string(first.substr(0, 8));
    int status = 0;
    const auto [p, ec] = std::from_chars(first.data() + 9, first.data() + 12, status);
    if (ec != std::errc{} || p != first.data() + 12 || status < 100 || status > 999) return std::nullopt;
    h.status = status;
    if (first.size() > 13) h.reason = std::string(first.substr(13));
    if (!parseHeaders(text.substr(eol + 2), h.headers)) return std::nullopt;
    return h;
}

std::optional<Absolute> parseAbsolute(std::string_view target) {
    constexpr std::string_view kScheme = "http://";
    if (target.size() <= kScheme.size() || !iequals(target.substr(0, kScheme.size()), kScheme)) return std::nullopt;
    std::string_view rest = target.substr(kScheme.size());
    const size_t slash = rest.find_first_of("/?#");
    const std::string_view auth = rest.substr(0, slash);
    auto origin = parseAuthority(auth, 80);
    if (!origin) return std::nullopt;
    Absolute a{std::move(*origin), slash == std::string_view::npos ? std::string("/") : std::string(rest.substr(slash))};
    if (const size_t hash = a.path.find('#'); hash != std::string::npos) a.path.resize(hash);
    if (a.path.empty() || a.path.front() != '/') a.path.insert(a.path.begin(), '/');
    return a;
}

std::string connectRequest(const Target& t, std::string_view user, std::string_view password) {
    const std::string auth = authority(t);
    std::string out = std::format("CONNECT {} HTTP/1.1\r\nHost: {}\r\n", auth, auth);
    if (!user.empty()) out += "Proxy-Authorization: Basic " + base64(std::string(user) + ":" + std::string(password)) + "\r\n";
    out += "Proxy-Connection: Keep-Alive\r\n\r\n";
    return out;
}

std::string forwardRequest(const Head& h, bool toProxy, std::string_view user, std::string_view password) {
    std::string target = h.target;
    if (!toProxy)
        if (const auto a = parseAbsolute(h.target)) target = a->path;
    std::string out = std::format("{} {} {}\r\n", h.method, target, h.version);
    const bool up = h.upgrade();
    appendHeaders(out, h.headers, up);
    if (toProxy && !user.empty())
        out += "Proxy-Authorization: Basic " + base64(std::string(user) + ":" + std::string(password)) + "\r\n";
    out += up ? "Connection: Upgrade\r\n\r\n" : "Connection: close\r\n\r\n";
    return out;
}

std::string forwardResponse(const Head& h) {
    std::string out = std::format("{} {} {}\r\n", h.version, h.status, h.reason);
    if (h.status == 101) {
        for (const auto& [k, v] : h.headers) out += k + ": " + v + "\r\n";
        return out + "\r\n";
    }
    appendHeaders(out, h.headers, false);
    out += "Connection: close\r\n\r\n";
    return out;
}

std::string errorResponse(int status, std::string_view reason, std::string_view detail) {
    std::string line(detail);
    std::replace(line.begin(), line.end(), '\r', ' ');
    std::replace(line.begin(), line.end(), '\n', ' ');
    const std::string body = "ShadeTube proxy: " + line + "\n";
    return std::format("HTTP/1.1 {} {}\r\nX-ShadeTube-Proxy: {}\r\nContent-Type: text/plain; charset=utf-8\r\n"
                       "Content-Length: {}\r\nConnection: close\r\n\r\n{}",
                       status, reason, line, body.size(), body);
}

} // namespace head

} // namespace st::proxy
