// proxy_test: the app-wide proxy (core/Proxy, core/ProxyProtocol).
//
//   wire     SOCKS5 greeting / methods / RFC 1929 / CONNECT requests (IPv4, IPv6, names) and replies byte for byte;
//            authorities, local names, base64, HTTP heads (requests, responses, absolute form, CONNECT, forwarded
//            requests and responses: hop-by-hop headers, Basic credentials, Upgrade), error answers
//   bridge   fake SOCKS5 and HTTP proxies (with and without credentials) and an origin server on 127.0.0.1 whose name
//            "origin.test" only the fake proxies know: WinHTTP (plain http through the bridge), a CONNECT tunnel,
//            YoutubeExplode's transport (http::get), raw sockets (openConnection); wrong / missing credentials, a dead
//            proxy, a proxy without an address and the wrong kind of proxy (fail with the bridge's 502, nothing reaches
//            the origin, the listener says why), "Yerel adresleri atla" (asked of the bridge: WinHTTP itself never
//            sends a loopback target to a proxy), Kapalı, live changes (a session per kind, tunnels of the previous
//            setting are cut), generation, isLocalHost without DNS, the browser arguments
//   curl     Linux, in place of the bridge (libcurl speaks to the proxies itself): the same fake servers through the
//            app's transports (http::get, getLimited, openConnection): socks5h names, credentials right / wrong /
//            missing, the HTTP proxy's absolute form and CONNECT, bypass, Kapalı, dead / wrong-kind proxies, the
//            listener's problems (core/Proxy reportCurl), live changes, proxyUrl()
//
// Offline. `proxy_test wire` / `proxy_test bridge` (Linux: `curl`) runs one part.
#include "core/Http.h"
#include "core/Proxy.h"
#include "core/ProxyProtocol.h"
#include "core/Utf.h"

#include "../TestSocket.h"
#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace st::proxy;
namespace s5 = st::proxy::socks5;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static std::string hex(const std::vector<uint8_t>& b) {
    std::string s;
    for (uint8_t v : b) {
        char x[4];
        std::snprintf(x, sizeof x, "%02x", v);
        s += x;
    }
    return s;
}

// ---- wire -----------------------------------------------------------------------------------------------------------

static void testWire() {
    std::printf("wire formats:\n");
    // Authorities.
    CHECK((parseAuthority("example.com:443") == Target{"example.com", 443}));
    CHECK((parseAuthority("[2001:db8::1]:8080") == Target{"2001:db8::1", 8080}));
    CHECK((parseAuthority("2001:db8::1", 80) == Target{"2001:db8::1", 80}));
    CHECK((parseAuthority("host", 80) == Target{"host", 80}));
    CHECK(!parseAuthority("host"));                       // a port is required without a default
    CHECK(!parseAuthority("host:0") && !parseAuthority("host:65536") && !parseAuthority("host:12a"));
    CHECK(!parseAuthority("user@host:1") && !parseAuthority("host:1/x") && !parseAuthority("") && !parseAuthority(":80"));
    CHECK(!parseAuthority("[::1:80") && !parseAuthority("[nothex]:80") && !parseAuthority("ex ample:80"));
    CHECK(authority({"2001:db8::1", 443}) == "[2001:db8::1]:443" && authority({"a.b", 1}) == "a.b:1");

    // Local names (no DNS).
    for (const char* h : {"localhost", "LOCALHOST.", "nas", "printer.local", "box.lan", "x.home.arpa", "srv.internal",
                          "127.0.0.1", "10.1.2.3", "192.168.1.20", "172.16.0.1", "169.254.1.1", "::1", "[::1]", "fe80::1",
                          "fd00::5", "100.64.0.1", "a.localhost"})
        if (!isLocalName(h)) {
            std::printf("  not local: %s\n", h);
            CHECK(false);
        }
    for (const char* h : {"www.youtube.com", "8.8.8.8", "2001:4860::8888", "music.example", "local.example.com", ""})
        if (isLocalName(h)) {
            std::printf("  local: %s\n", h);
            CHECK(false);
        }

    // base64 (RFC 4648 vectors) and Basic credentials.
    CHECK(base64("") == "" && base64("f") == "Zg==" && base64("fo") == "Zm8=" && base64("foo") == "Zm9v");
    CHECK(base64("foob") == "Zm9vYg==" && base64("fooba") == "Zm9vYmE=" && base64("foobar") == "Zm9vYmFy");
    CHECK(base64("Aladdin:open sesame") == "QWxhZGRpbjpvcGVuIHNlc2FtZQ==");

    // SOCKS5.
    CHECK(hex(s5::greeting(false)) == "050100");
    CHECK(hex(s5::greeting(true)) == "05020002");
    CHECK(s5::method(5, 0) == s5::Method::None && s5::method(5, 2) == s5::Method::Password);
    CHECK(s5::method(5, 0xFF) == s5::Method::Refused && s5::method(5, 1) == s5::Method::Invalid);
    CHECK(s5::method(4, 0) == s5::Method::Invalid && s5::method('H', 'T') == s5::Method::Invalid);
    CHECK(hex(*s5::passwordRequest("user", "pw")) == "010475736572027077");
    CHECK(hex(*s5::passwordRequest("u", "")) == "01017500");
    CHECK(!s5::passwordRequest("", "x") && !s5::passwordRequest(std::string(256, 'u'), "x") &&
          !s5::passwordRequest("u", std::string(256, 'p')));
    CHECK(s5::passwordRequest(std::string(255, 'u'), std::string(255, 'p'))->size() == 3 + 510);
    CHECK(s5::passwordAccepted(1, 0) && s5::passwordAccepted(5, 0) && !s5::passwordAccepted(1, 1) && !s5::passwordAccepted(2, 0));
    CHECK(hex(*s5::connectRequest({"1.2.3.4", 443})) == "050100010102030401bb");
    CHECK(hex(*s5::connectRequest({"::1", 80})) == "05010004000000000000000000000000000000010050");
    CHECK(hex(*s5::connectRequest({"www.youtube.com", 443})) == "050100030f7777772e796f75747562652e636f6d01bb");
    CHECK(!s5::connectRequest({std::string(256, 'a'), 1}) && !s5::connectRequest({"", 1}) && !s5::connectRequest({"a", 0}));
    {
        const uint8_t v4[] = {5, 0, 0, 1, 0}, v6[] = {5, 0, 0, 4, 0}, dn[] = {5, 0, 0, 3, 7}, bad[] = {5, 0, 1, 1, 0},
                      atyp[] = {5, 0, 0, 9, 0}, empty[] = {5, 0, 0, 3, 0}, ver[] = {4, 0, 0, 1, 0};
        CHECK(s5::replyLength(v4) == 10 && s5::replyLength(v6) == 22 && s5::replyLength(dn) == 4 + 1 + 7 + 2);
        CHECK(s5::replyLength(bad) == 0 && s5::replyLength(atyp) == 0 && s5::replyLength(empty) == 0 && s5::replyLength(ver) == 0);
    }
    CHECK(std::strcmp(s5::replyText(5), "connection refused") == 0 && std::strcmp(s5::replyText(0x42), "unknown error") == 0);

    // HTTP heads.
    CHECK(head::length("GET / HTTP/1.1\r\nHost: a\r\n") == 0);
    CHECK(head::length("GET / HTTP/1.1\r\nHost: a\r\n\r\nBODY") == 27);
    {
        const auto h = head::parseRequest("CONNECT www.youtube.com:443 HTTP/1.1\r\nHost: www.youtube.com:443\r\n"
                                          "Proxy-Connection: Keep-Alive\r\n\r\n");
        CHECK(h && h->method == "CONNECT" && h->target == "www.youtube.com:443" && h->version == "HTTP/1.1");
        CHECK(h && h->header("host") == std::optional<std::string>("www.youtube.com:443") && !h->header("x"));
    }
    CHECK(!head::parseRequest("GET /\r\n\r\n") && !head::parseRequest("GET / HTTP/2\r\n\r\n") &&
          !head::parseRequest("GET / HTTP/1.1\r\nNoColon\r\n\r\n") && !head::parseRequest("GET / HTTP/1.1\r\n folded: x\r\n\r\n"));
    {
        const auto r = head::parseResponse("HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"x\"\r\n\r\n");
        CHECK(r && r->status == 407 && r->reason == "Proxy Authentication Required" && r->header("proxy-authenticate"));
        const auto ok = head::parseResponse("HTTP/1.0 200\r\n\r\n");
        CHECK(ok && ok->status == 200 && ok->reason.empty());
        CHECK(!head::parseResponse("ICY 200 OK\r\n\r\n") && !head::parseResponse("HTTP/1.1 2x0 OK\r\n\r\n") &&
              !head::parseResponse("\x05\x00\x00\x01"));
    }
    {
        const auto a = head::parseAbsolute("http://Example.com:8080/a/b?c=d#frag");
        CHECK(a && a->origin == (Target{"Example.com", 8080}) && a->path == "/a/b?c=d");
        const auto b = head::parseAbsolute("http://[::1]?x=1");
        CHECK(b && b->origin == (Target{"::1", 80}) && b->path == "/?x=1");
        const auto c = head::parseAbsolute("HTTP://host");
        CHECK(c && c->origin.port == 80 && c->path == "/");
        CHECK(!head::parseAbsolute("https://host/") && !head::parseAbsolute("/relative") && !head::parseAbsolute("http://") &&
              !head::parseAbsolute("http://u@host/"));
    }
    CHECK(head::connectRequest({"www.youtube.com", 443}, "", "") ==
          "CONNECT www.youtube.com:443 HTTP/1.1\r\nHost: www.youtube.com:443\r\nProxy-Connection: Keep-Alive\r\n\r\n");
    CHECK(head::connectRequest({"::1", 443}, "Aladdin", "open sesame") ==
          "CONNECT [::1]:443 HTTP/1.1\r\nHost: [::1]:443\r\nProxy-Authorization: Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==\r\n"
          "Proxy-Connection: Keep-Alive\r\n\r\n");
    {
        const auto h = head::parseRequest("GET http://radio.example:8000/stream?x=1 HTTP/1.1\r\nHost: radio.example:8000\r\n"
                                          "Proxy-Connection: Keep-Alive\r\nConnection: keep-alive\r\nKeep-Alive: 300\r\n"
                                          "Proxy-Authorization: Basic Zm9v\r\nIcy-MetaData: 1\r\nTE: trailers\r\n\r\n");
        CHECK(h.has_value());
        CHECK(head::forwardRequest(*h, false, "", "") ==
              "GET /stream?x=1 HTTP/1.1\r\nHost: radio.example:8000\r\nIcy-MetaData: 1\r\nConnection: close\r\n\r\n");
        CHECK(head::forwardRequest(*h, true, "u", "p") ==
              "GET http://radio.example:8000/stream?x=1 HTTP/1.1\r\nHost: radio.example:8000\r\nIcy-MetaData: 1\r\n"
              "Proxy-Authorization: Basic dTpw\r\nConnection: close\r\n\r\n");
        const auto ws = head::parseRequest("GET http://broker.example/mqtt HTTP/1.1\r\nHost: broker.example\r\n"
                                           "Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Protocol: mqtt\r\n\r\n");
        CHECK(ws && ws->upgrade());
        CHECK(head::forwardRequest(*ws, false, "", "") ==
              "GET /mqtt HTTP/1.1\r\nHost: broker.example\r\nUpgrade: websocket\r\nSec-WebSocket-Protocol: mqtt\r\n"
              "Connection: Upgrade\r\n\r\n");
    }
    {
        const auto r = head::parseResponse("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\nKeep-Alive: timeout=5\r\n\r\n");
        CHECK(r && head::forwardResponse(*r) == "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n");
        const auto up = head::parseResponse("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n");
        CHECK(up && head::forwardResponse(*up) == "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n");
    }
    {
        const std::string e = head::errorResponse(502, "Bad Gateway", "SOCKS5 proxy 1.2.3.4:1080: refused\r\nX-Evil: 1");
        CHECK(e.starts_with("HTTP/1.1 502 Bad Gateway\r\n") && e.find("\r\nX-Evil") == std::string::npos);
        const auto h = head::parseResponse(e);
        CHECK(h && h->status == 502 && h->header("content-length") && h->header("x-shadetube-proxy"));
    }
}

// ---- fake servers ---------------------------------------------------------------------------------------------------

namespace {

struct Listener {
    SOCKET s = INVALID_SOCKET;
    uint16_t port = 0;
    std::thread t;
};

Listener listenOn(std::function<void(SOCKET)> serve) {
    Listener l;
    l.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_type len = sizeof a;
    bind(l.s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    listen(l.s, 64);
    getsockname(l.s, reinterpret_cast<sockaddr*>(&a), &len);
    l.port = ntohs(a.sin_port);
    l.t = std::thread([s = l.s, serve] {
        for (;;) {
            SOCKET c = accept(s, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            std::thread([c, serve] {
                serve(c);
                closesocket(c);
            }).detach();
        }
    });
    l.t.detach();
    return l;
}

uint16_t deadPort() {   // a port nothing listens on (bound, then closed)
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_type len = sizeof a;
    bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    closesocket(s);
    return ntohs(a.sin_port);
}

bool sendStr(SOCKET s, const std::string& d) {
    size_t off = 0;
    while (off < d.size()) {
        const int n = send(s, d.data() + off, static_cast<int>(d.size() - off), 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool recvN(SOCKET s, void* buf, int n) {
    auto* p = static_cast<char*>(buf);
    while (n > 0) {
        const int r = recv(s, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

// Reads up to the end of an HTTP head; what follows stays in `buf` after the returned length.
size_t recvHead(SOCKET s, std::string& buf) {
    char c[2048];
    for (;;) {
        if (const size_t n = head::length(buf)) return n;
        const int r = recv(s, c, sizeof c, 0);
        if (r <= 0) return 0;
        buf.append(c, static_cast<size_t>(r));
    }
}

void relay(SOCKET a, SOCKET b) {
    char buf[16384];
    for (;;) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(a, &rd);
        FD_SET(b, &rd);
        if (select(static_cast<int>(std::max(a, b)) + 1, &rd, nullptr, nullptr, nullptr) <= 0) return;
        for (auto [from, to] : {std::pair{a, b}, std::pair{b, a}}) {
            if (!FD_ISSET(from, &rd)) continue;
            const int n = recv(from, buf, sizeof buf, 0);
            if (n <= 0 || !sendStr(to, std::string(buf, static_cast<size_t>(n)))) return;
        }
    }
}

SOCKET dial(uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

struct Log {
    std::mutex m;
    std::vector<std::string> lines;
    void add(std::string s) {
        std::lock_guard l(m);
        lines.push_back(std::move(s));
    }
    size_t count() {
        std::lock_guard l(m);
        return lines.size();
    }
    bool has(const std::string& s) {
        std::lock_guard l(m);
        for (auto& x : lines)
            if (x == s) return true;
        return false;
    }
    std::string last() {
        std::lock_guard l(m);
        return lines.empty() ? std::string() : lines.back();
    }
};

uint16_t g_originPort = 0;
std::atomic<int> g_originHits{0};
Log g_originLog;

// The origin: answers every request on a connection (keep-alive) with "origin:<path>".
void serveOrigin(SOCKET c) {
    std::string buf;
    for (;;) {
        const size_t n = recvHead(c, buf);
        if (!n) return;
        const auto h = head::parseRequest(std::string_view(buf).substr(0, n));
        buf.erase(0, n);
        if (!h) return;
        ++g_originHits;
        g_originLog.add(h->target);
        const std::string body = "origin:" + h->target;
        const bool close = h->header("connection") && _stricmp(h->header("connection")->c_str(), "close") == 0;
        if (!sendStr(c, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
                            (close ? "\r\nConnection: close" : "") + "\r\n\r\n" + body))
            return;
        if (close) return;
    }
}

// "origin.test" exists only for the fake proxies (it never resolves on this PC).
SOCKET dialTarget(const std::string& host, uint16_t port) {
    if (host == "origin.test" || host == "127.0.0.1" || host == "localhost") return dial(port);
    return INVALID_SOCKET;
}

struct Socks {
    std::string user, pass;   // "" = no authentication
    Log log;
};

void serveSocks(SOCKET c, Socks& cfg) {
    uint8_t h[2];
    if (!recvN(c, h, 2) || h[0] != 5) return;
    std::vector<uint8_t> methods(h[1]);
    if (!recvN(c, methods.data(), h[1])) return;
    const bool wantAuth = !cfg.user.empty();
    const bool offered = std::find(methods.begin(), methods.end(), wantAuth ? 2 : 0) != methods.end();
    if (!offered) {
        sendStr(c, std::string("\x05\xFF", 2));
        cfg.log.add("refused: methods");
        return;
    }
    sendStr(c, std::string("\x05", 1) + static_cast<char>(wantAuth ? 2 : 0));
    if (wantAuth) {
        uint8_t v[2];
        if (!recvN(c, v, 2)) return;
        std::string u(v[1], '\0');
        if (!recvN(c, u.data(), v[1])) return;
        uint8_t pl;
        if (!recvN(c, &pl, 1)) return;
        std::string p(pl, '\0');
        if (!recvN(c, p.data(), pl)) return;
        const bool ok = u == cfg.user && p == cfg.pass;
        sendStr(c, std::string("\x01", 1) + static_cast<char>(ok ? 0 : 1));
        if (!ok) {
            cfg.log.add("refused: credentials");
            return;
        }
    }
    uint8_t r[4];
    if (!recvN(c, r, 4) || r[1] != 1) return;
    std::string host;
    if (r[3] == 1) {
        uint8_t a[4];
        recvN(c, a, 4);
        host = std::to_string(a[0]) + "." + std::to_string(a[1]) + "." + std::to_string(a[2]) + "." + std::to_string(a[3]);
    } else if (r[3] == 3) {
        uint8_t n;
        recvN(c, &n, 1);
        host.assign(n, '\0');
        recvN(c, host.data(), n);
        host = "name:" + host;
    } else {
        return;
    }
    uint8_t pb[2];
    recvN(c, pb, 2);
    const uint16_t port = static_cast<uint16_t>((pb[0] << 8) | pb[1]);
    cfg.log.add(host + ":" + std::to_string(port));
    SOCKET t = dialTarget(host.starts_with("name:") ? host.substr(5) : host, port);
    if (t == INVALID_SOCKET) {
        sendStr(c, std::string("\x05\x05\x00\x01\x00\x00\x00\x00\x00\x00", 10));
        return;
    }
    sendStr(c, std::string("\x05\x00\x00\x01\x7f\x00\x00\x01\x00\x00", 10));
    relay(c, t);
    closesocket(t);
}

struct HttpProxy {
    std::string user, pass;
    Log log;
};

void serveHttpProxy(SOCKET c, HttpProxy& cfg) {
#ifndef _WIN32
    // Not HTTP at all (a SOCKS5 greeting): 400 at once, as a strict proxy answers (libcurl would otherwise wait for the
    // method reply up to its connect timeout).
    char first = 0;
    if (recv(c, &first, 1, MSG_PEEK) == 1 && first == 5) {
        sendStr(c, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
#endif
    std::string buf;
    const size_t n = recvHead(c, buf);
    if (!n) return;
    const auto h = head::parseRequest(std::string_view(buf).substr(0, n));
    if (!h) return;
    if (!cfg.user.empty()) {
        const auto auth = h->header("proxy-authorization");
        if (!auth || *auth != "Basic " + base64(cfg.user + ":" + cfg.pass)) {
            cfg.log.add(std::string("407 ") + h->method);
            sendStr(c, "HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"test\"\r\n"
                       "Content-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
    }
    cfg.log.add(h->method + " " + h->target);
    if (h->method == "CONNECT") {
        const auto t = parseAuthority(h->target);
        SOCKET up = t ? dialTarget(t->host, t->port) : INVALID_SOCKET;
        if (up == INVALID_SOCKET) {
            sendStr(c, "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        sendStr(c, "HTTP/1.1 200 Connection established\r\n\r\n");
        relay(c, up);
        closesocket(up);
        return;
    }
    const auto a = head::parseAbsolute(h->target);
    SOCKET up = a ? dialTarget(a->origin.host, a->origin.port) : INVALID_SOCKET;
    if (up == INVALID_SOCKET) return;
    sendStr(up, head::forwardRequest(*h, false, "", "") + buf.substr(n));
    relay(c, up);
    closesocket(up);
}

#ifdef _WIN32
// WinHTTP GET the way the app's module-wide users do it: a SessionSet, the session for the setting now. Returns the
// status (0 = failed, `err` = the WinHTTP error).
struct Got {
    int status = 0;
    DWORD err = 0;
    std::string body;
};

SessionSet* g_sessions = nullptr;

Got wget(const std::wstring& url) {
    Got g;
    URL_COMPONENTS u{sizeof u};
    wchar_t host[256] = {}, path[1024] = {};
    u.lpszHostName = host;
    u.dwHostNameLength = 256;
    u.lpszUrlPath = path;
    u.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u)) return g;
    HINTERNET con = WinHttpConnect(static_cast<HINTERNET>(g_sessions->get()), host, u.nPort, 0);
    HINTERNET req = WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD st = 0, sz = sizeof st;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz,
                            WINHTTP_NO_HEADER_INDEX);
        g.status = static_cast<int>(st);
        char buf[4096];
        DWORD got = 0;
        while (WinHttpReadData(req, buf, sizeof buf, &got) && got) g.body.append(buf, got);
    } else {
        g.err = GetLastError();
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);
    return g;
}

std::wstring originUrl(const char* host, const std::string& path) {
    return st::toWide(std::string("http://") + host + ":" + std::to_string(g_originPort) + path);
}
#else
// http::get, the way the app's requests go (the shared transport). status 0 = failed (`err` = why).
struct Got {
    int status = 0;
    std::string err, body;
};

Got cget(const std::string& url) {
    Got g;
    try {
        const auto r = st::http::get(url);
        g.status = r.statusCode;
        g.body = r.body;
    } catch (const std::exception& e) {
        g.err = e.what();
    }
    return g;
}

std::string originUrl(const char* host, const std::string& path) {
    return std::string("http://") + host + ":" + std::to_string(g_originPort) + path;
}

// openConnection to the origin's port (raw sockets: Shoutcast's ICY path).
SOCKET rawConnect(const std::string& host, std::string& err, int timeoutMs = 5000) {
    return openConnection(host, g_originPort, timeoutMs, nullptr, err);
}
#endif

std::mutex g_reportsM;
std::vector<Report> g_reports;

Problem lastReported() {
    std::lock_guard l(g_reportsM);
    return g_reports.empty() ? Problem::None : g_reports.back().problem;
}
void clearReports() {
    std::lock_guard l(g_reportsM);
    g_reports.clear();
}

Config socksAt(uint16_t port, std::string user = {}, std::string pass = {}) {
    Config c;
    c.mode = Mode::Socks5;
    c.host = "127.0.0.1";
    c.port = port;
    c.user = std::move(user);
    c.password = std::move(pass);
    return c;
}

Config httpAt(uint16_t port, std::string user = {}, std::string pass = {}) {
    Config c = socksAt(port, std::move(user), std::move(pass));
    c.mode = Mode::Http;
    return c;
}

#ifdef _WIN32
// A raw CONNECT through the bridge; returns the socket after "200" (INVALID_SOCKET otherwise) and the status line.
SOCKET bridgeConnect(const std::string& target, std::string& statusLine) {
    SOCKET s = dial(bridgePort());
    if (s == INVALID_SOCKET) return s;
    sendStr(s, "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n");
    std::string buf;
    const size_t n = recvHead(s, buf);
    statusLine = buf.substr(0, buf.find("\r\n"));
    if (!n || !statusLine.starts_with("HTTP/1.1 200")) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}
#endif

std::string getOver(SOCKET s, const std::string& path) {
    sendStr(s, "GET " + path + " HTTP/1.1\r\nHost: origin.test\r\n\r\n");
    std::string buf;
    const size_t n = recvHead(s, buf);
    if (!n) return {};
    const auto h = head::parseResponse(std::string_view(buf).substr(0, n));
    if (!h || !h->header("content-length")) return {};
    const size_t len = std::stoul(*h->header("content-length"));
    while (buf.size() < n + len) {
        char c[1024];
        const int r = recv(s, c, sizeof c, 0);
        if (r <= 0) break;
        buf.append(c, static_cast<size_t>(r));
    }
    return buf.substr(n, len);
}

} // namespace

#ifdef _WIN32
static void testBridge() {
    std::printf("bridge:\n");
    const auto t0 = std::chrono::steady_clock::now();
    auto section = [t0](const char* name) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  [%5.1fs] %s\n", ms / 1000.0, name);
    };
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    setListener([](const Report& r) {
        std::lock_guard l(g_reportsM);
        g_reports.push_back(r);
    });
    static SessionSet sessions(L"proxy_test", 0, [](void* s) { WinHttpSetTimeouts(static_cast<HINTERNET>(s), 10000, 10000, 10000, 10000); });
    g_sessions = &sessions;

    g_originPort = listenOn(serveOrigin).port;
    static Socks open, locked{"alice", "s3cret:pw"};
    static HttpProxy hopen, hlocked{"bob", "pa ss"};
    const uint16_t openPort = listenOn([](SOCKET c) { serveSocks(c, open); }).port;
    const uint16_t lockedPort = listenOn([](SOCKET c) { serveSocks(c, locked); }).port;
    const uint16_t hopenPort = listenOn([](SOCKET c) { serveHttpProxy(c, hopen); }).port;
    const uint16_t hlockedPort = listenOn([](SOCKET c) { serveHttpProxy(c, hlocked); }).port;
    const uint16_t dead = deadPort();

    // Sistem: the automatic (Windows') proxy; Kapalı: direct.
    CHECK(mode() == Mode::System && sessionKind() == SessionKind::Automatic && browserArguments().empty());
    {
        Config off;
        off.mode = Mode::Off;
        configure(off);
        CHECK(sessionKind() == SessionKind::None && browserArguments() == L"--no-proxy-server");
        const int before = g_originHits;
        const Got g = wget(originUrl("127.0.0.1", "/off"));
        CHECK(g.status == 200 && g.body == "origin:/off" && g_originHits == before + 1);
    }

    // SOCKS5 without credentials: plain http through the bridge, the name resolved by the proxy.
    const uint64_t gen0 = generation();
    configure(socksAt(openPort));
    CHECK(generation() == gen0 + 1);
    configure(socksAt(openPort));
    CHECK(generation() == gen0 + 1);   // the same setting: nothing changes
    CHECK(bridgePort() != 0 && sessionKind() == SessionKind::Bridge && bridgeProxyName() == L"127.0.0.1:" + std::to_wstring(bridgePort()));
    CHECK(browserArguments().starts_with(L"--proxy-server=http://127.0.0.1:" + std::to_wstring(bridgePort())));
    // WebView2 resolves no names itself and sends no DNS over HTTPS or WebRTC UDP past the proxy.
    CHECK(browserArguments().find(L"\"--host-resolver-rules=MAP * ~NOTFOUND , EXCLUDE 127.0.0.1\"") != std::wstring::npos);
    CHECK(browserArguments().find(L"--disable-features=DnsOverHttps") != std::wstring::npos);
    CHECK(browserArguments().find(L"--force-webrtc-ip-handling-policy=disable_non_proxied_udp") != std::wstring::npos);
    {
        const Got g = wget(originUrl("origin.test", "/a?x=1"));
        CHECK(g.status == 200 && g.body == "origin:/a?x=1");
        CHECK(open.log.has("name:origin.test:" + std::to_string(g_originPort)));
        std::printf("  plain http via SOCKS5: %d/%lu \"%s\" (proxy saw %s)\n", g.status, g.err, g.body.c_str(), open.log.last().c_str());
    }
    {   // a CONNECT tunnel through the bridge (what WinHTTP does for https://, WebView2 for everything)
        std::string line;
        SOCKET s = bridgeConnect("origin.test:" + std::to_string(g_originPort), line);
        CHECK(s != INVALID_SOCKET);
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/tunnel") == "origin:/tunnel");
            CHECK(getOver(s, "/tunnel2") == "origin:/tunnel2");   // the tunnel stays open (keep-alive inside)
            closesocket(s);
        }
    }
    {   // YoutubeExplode's transport (http::client(): the shared one, a client per proxy kind)
        const size_t before = open.log.count();
        const auto r = st::http::get("http://origin.test:" + std::to_string(g_originPort) + "/yte");
        CHECK(r.statusCode == 200 && r.body == "origin:/yte" && open.log.count() == before + 1);
    }
    {   // raw sockets (Shoutcast's ICY path)
        std::string err;
        const auto s = static_cast<SOCKET>(openConnection("origin.test", g_originPort, 5000, nullptr, err));
        CHECK(s != INVALID_SOCKET);
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/raw") == "origin:/raw");
            closesocket(s);
        }
    }
    {   // a bridge refuses junk and https absolute forms
        SOCKET s = dial(bridgePort());
        sendStr(s, "GET https://origin.test/ HTTP/1.1\r\nHost: origin.test\r\n\r\n");
        std::string buf;
        recvHead(s, buf);
        CHECK(buf.starts_with("HTTP/1.1 400"));
        closesocket(s);
    }

    section("bypass");
    // Bypass: a local target goes direct only with "Yerel adresleri atla". (Asked of the bridge itself: WinHTTP never
    // sends a loopback target to a proxy, and the fake origin only listens on 127.0.0.1.)
    {
        const std::string local = "127.0.0.1:" + std::to_string(g_originPort);
        const size_t before = open.log.count();
        std::string line;
        SOCKET s = bridgeConnect(local, line);
        CHECK(s != INVALID_SOCKET && open.log.count() == before + 1 && open.log.last() == local);
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/through") == "origin:/through");
            closesocket(s);
        }
        Config c = socksAt(openPort);
        c.bypassLocal = true;
        configure(c);
        const int hits = g_originHits;
        s = bridgeConnect(local, line);
        CHECK(s != INVALID_SOCKET && open.log.count() == before + 1);
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/direct") == "origin:/direct" && g_originHits == hits + 1);
            closesocket(s);
        }
        const Got n = wget(originUrl("origin.test", "/named"));   // not local: still the proxy
        CHECK(n.status == 200 && open.log.count() == before + 2);
    }

    section("SOCKS5 credentials");
    // Credentials: SOCKS5 (RFC 1929) right, wrong, missing.
    {
        configure(socksAt(lockedPort, "alice", "s3cret:pw"));
        const Got g = wget(originUrl("origin.test", "/locked"));
        CHECK(g.status == 200 && locked.log.last() == "name:origin.test:" + std::to_string(g_originPort));
        clearReports();
        configure(socksAt(lockedPort, "alice", "wrong"));
        const int hits = g_originHits;
        const Got w = wget(originUrl("origin.test", "/wrong"));
        CHECK(w.status != 200 && g_originHits == hits && lastReported() == Problem::AuthFailed);
        CHECK(lastProblem().problem == Problem::AuthFailed && lastProblem().detail.find("wrong") == std::string::npos);
        std::printf("  wrong SOCKS5 password: status %d, WinHTTP %lu, \"%s\"\n", w.status, w.err, lastProblem().detail.c_str());
        clearReports();
        configure(socksAt(lockedPort));
        const Got m = wget(originUrl("origin.test", "/missing"));
        CHECK(m.status != 200 && g_originHits == hits && lastReported() == Problem::AuthRequired);
    }

    section("HTTP proxy");
    // HTTP proxy: CONNECT and absolute-form requests, Basic credentials.
    {
        configure(httpAt(hopenPort));
        const Got g = wget(originUrl("origin.test", "/hp"));
        CHECK(g.status == 200 && g.body == "origin:/hp");
        CHECK(hopen.log.has("GET http://origin.test:" + std::to_string(g_originPort) + "/hp"));
        std::string line;
        SOCKET s = bridgeConnect("origin.test:" + std::to_string(g_originPort), line);
        CHECK(s != INVALID_SOCKET && hopen.log.has("CONNECT origin.test:" + std::to_string(g_originPort)));
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/hpt") == "origin:/hpt");
            closesocket(s);
        }
        configure(httpAt(hlockedPort, "bob", "pa ss"));
        const Got a = wget(originUrl("origin.test", "/auth"));
        CHECK(a.status == 200 && hlocked.log.last() == "GET http://origin.test:" + std::to_string(g_originPort) + "/auth");
        s = bridgeConnect("origin.test:" + std::to_string(g_originPort), line);
        CHECK(s != INVALID_SOCKET);
        if (s != INVALID_SOCKET) closesocket(s);
        clearReports();
        configure(httpAt(hlockedPort, "bob", "nope"));
        const int hits = g_originHits;
        const Got w = wget(originUrl("origin.test", "/auth-wrong"));
        CHECK(w.status != 200 && g_originHits == hits && lastReported() == Problem::AuthFailed);
        std::printf("  wrong HTTP proxy password (plain http): status %d\n", w.status);
        clearReports();
        s = bridgeConnect("origin.test:" + std::to_string(g_originPort), line);
        CHECK(s == INVALID_SOCKET && line.starts_with("HTTP/1.1 502") && lastReported() == Problem::AuthFailed);
        configure(httpAt(hlockedPort));
        clearReports();
        s = bridgeConnect("origin.test:" + std::to_string(g_originPort), line);
        CHECK(s == INVALID_SOCKET && lastReported() == Problem::AuthRequired);
    }

    section("dead proxies");
    // A dead proxy, a proxy without an address, the wrong kind: everything fails, nothing reaches the origin.
    for (const Config& c : {socksAt(dead), httpAt(dead), [] {
                                Config n;
                                n.mode = Mode::Socks5;
                                return n;
                            }(), httpAt(openPort) /* a SOCKS5 server spoken to as HTTP */, socksAt(hopenPort)}) {
        clearReports();
        configure(c);
        const int hits = g_originHits;
        // "origin.test" would not resolve here either: the bridge's 502 shows it went there (and stopped there).
        const Got plain = wget(originUrl("origin.test", "/leak"));
        const Got tls = wget(L"https://origin.test:" + std::to_wstring(g_originPort) + L"/leak");
        std::string err, line;
        const auto raw = static_cast<SOCKET>(openConnection("127.0.0.1", g_originPort, 3000, nullptr, err));
        const SOCKET tunnel = bridgeConnect("127.0.0.1:" + std::to_string(g_originPort), line);
        CHECK(plain.status == 502 && tls.status == 502 && raw == INVALID_SOCKET && tunnel == INVALID_SOCKET);
        CHECK(g_originHits == hits);
        const Problem p = lastReported();
        CHECK(proxyDown(p));
        std::printf("  %s %s:%u -> plain %d/%lu, https %d/%lu, raw \"%s\"\n", modeName(c.mode), c.host.c_str(), c.port,
                    plain.status, plain.err, tls.status, tls.err, err.c_str());
    }
    clearReports();

    section("live changes");
    // Live: each request takes the session of the setting now (a pooled connection of another setting is never
    // reused); a tunnel of the old setting is cut.
    {
        Config off;
        off.mode = Mode::Off;
        configure(off);
        const Got a = wget(originUrl("127.0.0.1", "/keep1"));
        CHECK(a.status == 200);
        configure(socksAt(openPort));
        const size_t before = open.log.count();
        const Got b = wget(originUrl("origin.test", "/keep2"));
        CHECK(b.status == 200 && open.log.count() == before + 1);
        configure(httpAt(hopenPort));
        const size_t hbefore = hopen.log.count();
        const Got c = wget(originUrl("origin.test", "/keep3"));
        CHECK(c.status == 200 && hopen.log.count() == hbefore + 1 && open.log.count() == before + 1);
        configure(off);
        const Got d = wget(originUrl("127.0.0.1", "/keep4"));
        CHECK(d.status == 200 && hopen.log.count() == hbefore + 1);
        configure(httpAt(hopenPort));

        std::string line;
        SOCKET s = bridgeConnect("origin.test:" + std::to_string(g_originPort), line);
        CHECK(s != INVALID_SOCKET);
        configure(socksAt(openPort));   // the tunnel above belongs to the HTTP proxy setting
        DWORD ms = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof ms);
        char x;
        const auto cutAt = std::chrono::steady_clock::now();
        const int r = recv(s, &x, 1, 0);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - cutAt).count();
        CHECK(r == 0 && took < 2000);
        closesocket(s);
    }

    section("isLocalHost");
    // isLocalHost: no DNS through a proxy (the LAN's names count as local).
    CHECK(st::http::isLocalHost("nas", true) && st::http::isLocalHost("tv.local", true) && st::http::isLocalHost("10.0.0.1", true));
    CHECK(!st::http::isLocalHost("no-such-name.invalid", true) && !st::http::isLocalHost("www.example.com", true));

    Config sys;
    configure(sys);
    CHECK(mode() == Mode::System && browserArguments().empty());
    setListener(nullptr);
    section("done");
}

#else
static void testCurl() {
    std::printf("curl:\n");
    const auto t0 = std::chrono::steady_clock::now();
    auto section = [t0](const char* name) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  [%5.1fs] %s\n", ms / 1000.0, name);
    };
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    setListener([](const Report& r) {
        std::lock_guard l(g_reportsM);
        g_reports.push_back(r);
    });

    g_originPort = listenOn(serveOrigin).port;
    static Socks open, locked{"alice", "s3cret:pw"};
    static HttpProxy hopen, hlocked{"bob", "pa ss"};
    const uint16_t openPort = listenOn([](SOCKET c) { serveSocks(c, open); }).port;
    const uint16_t lockedPort = listenOn([](SOCKET c) { serveSocks(c, locked); }).port;
    const uint16_t hopenPort = listenOn([](SOCKET c) { serveHttpProxy(c, hopen); }).port;
    const uint16_t hlockedPort = listenOn([](SOCKET c) { serveHttpProxy(c, hlocked); }).port;
    const uint16_t dead = deadPort();
    const std::string port = std::to_string(g_originPort);

    // Sistem: the environment's / the desktop's proxy (none here); Kapalı: direct.
    CHECK(mode() == Mode::System && proxyUrl().empty());
    {
        Config off;
        off.mode = Mode::Off;
        configure(off);
        CHECK(proxyUrl() == "direct");
        const int before = g_originHits;
        const Got g = cget(originUrl("127.0.0.1", "/off"));
        CHECK(g.status == 200 && g.body == "origin:/off" && g_originHits == before + 1);
    }

    // SOCKS5 without credentials: the name resolved by the proxy (socks5h).
    const uint64_t gen0 = generation();
    configure(socksAt(openPort));
    CHECK(generation() == gen0 + 1);
    configure(socksAt(openPort));
    CHECK(generation() == gen0 + 1);   // the same setting: nothing changes
    CHECK(proxyUrl() == "socks5h://127.0.0.1:" + std::to_string(openPort));
    {
        const Got g = cget(originUrl("origin.test", "/a?x=1"));
        CHECK(g.status == 200 && g.body == "origin:/a?x=1");
        CHECK(open.log.has("name:origin.test:" + port));
        std::printf("  plain http via SOCKS5: %d \"%s\" (proxy saw %s)\n", g.status, g.body.c_str(), open.log.last().c_str());
    }
    {   // raw sockets
        std::string err;
        const SOCKET s = rawConnect("origin.test", err);
        CHECK(s != INVALID_SOCKET);
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/raw") == "origin:/raw");
            CHECK(getOver(s, "/raw2") == "origin:/raw2");   // the tunnel stays open (keep-alive inside)
            closesocket(s);
        }
    }
    {   // getLimited (podcasts, artwork, radio lists) through the proxy too
        st::http::Limits lim;
        lim.maxBytes = 1024;
        lim.timeout = std::chrono::seconds(10);
        const auto r = st::http::getLimited(originUrl("origin.test", "/limited"), lim);
        CHECK(r.statusCode == 200 && r.body == "origin:/limited");
    }

    section("bypass");
    {
        // libcurl reuses a pooled connection through the same proxy (no new handshake for the proxy to log): each
        // section starts from an empty pool, as after a network change.
        st::http::networkChanged();
        const size_t before = open.log.count();
        const Got through = cget(originUrl("127.0.0.1", "/through"));   // without "Yerel adresleri atla": the proxy
        CHECK(through.status == 200 && open.log.count() == before + 1 && open.log.last() == "127.0.0.1:" + port);
        Config c = socksAt(openPort);
        c.bypassLocal = true;
        configure(c);
        const int hits = g_originHits;
        const Got direct = cget(originUrl("127.0.0.1", "/direct"));
        CHECK(direct.status == 200 && open.log.count() == before + 1 && g_originHits == hits + 1);
        std::string err;
        const SOCKET s = rawConnect("127.0.0.1", err);
        CHECK(s != INVALID_SOCKET && open.log.count() == before + 1);
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/rawdirect") == "origin:/rawdirect");
            closesocket(s);
        }
        const Got n = cget(originUrl("origin.test", "/named"));   // not local: still the proxy
        CHECK(n.status == 200 && open.log.count() == before + 2);
    }

    section("SOCKS5 credentials");
    {
        configure(socksAt(lockedPort, "alice", "s3cret:pw"));
        const Got g = cget(originUrl("origin.test", "/locked"));
        CHECK(g.status == 200 && locked.log.last() == "name:origin.test:" + port);
        clearReports();
        configure(socksAt(lockedPort, "alice", "wrong"));
        const int hits = g_originHits;
        const Got w = cget(originUrl("origin.test", "/wrong"));
        CHECK(w.status == 0 && g_originHits == hits && lastReported() == Problem::AuthFailed);
        CHECK(lastProblem().problem == Problem::AuthFailed && lastProblem().detail.find("wrong") == std::string::npos);
        std::printf("  wrong SOCKS5 password: \"%s\"\n", lastProblem().detail.c_str());
        clearReports();
        std::string err;
        CHECK(rawConnect("origin.test", err) == INVALID_SOCKET && lastReported() == Problem::AuthFailed);
        clearReports();
        configure(socksAt(lockedPort));
        const Got m = cget(originUrl("origin.test", "/missing"));
        CHECK(m.status == 0 && g_originHits == hits && lastReported() == Problem::AuthRequired);
        configure(socksAt(lockedPort, "alice", "s3cret:pw"));
        CHECK(cget(originUrl("origin.test", "/again")).status == 200 && lastProblem().problem == Problem::None);
    }

    section("HTTP proxy");
    {
        configure(httpAt(hopenPort));
        CHECK(proxyUrl() == "http://127.0.0.1:" + std::to_string(hopenPort));
        const Got g = cget(originUrl("origin.test", "/hp"));
        CHECK(g.status == 200 && g.body == "origin:/hp");
        CHECK(hopen.log.has("GET http://origin.test:" + port + "/hp"));
        std::string err;
        SOCKET s = rawConnect("origin.test", err);
        CHECK(s != INVALID_SOCKET && hopen.log.has("CONNECT origin.test:" + port));
        if (s != INVALID_SOCKET) {
            CHECK(getOver(s, "/hpt") == "origin:/hpt");
            closesocket(s);
        }
        configure(httpAt(hlockedPort, "bob", "pa ss"));
        CHECK(proxyUrl().starts_with("http://bob:") && proxyUrl().find("pa ss") == std::string::npos);
        const Got a = cget(originUrl("origin.test", "/auth"));
        CHECK(a.status == 200 && hlocked.log.last() == "GET http://origin.test:" + port + "/auth");
        s = rawConnect("origin.test", err);
        CHECK(s != INVALID_SOCKET);
        if (s != INVALID_SOCKET) closesocket(s);
        clearReports();
        configure(httpAt(hlockedPort, "bob", "nope"));
        const int hits = g_originHits;
        const Got w = cget(originUrl("origin.test", "/auth-wrong"));
        CHECK(w.status == 407 && g_originHits == hits && lastReported() == Problem::AuthFailed);
        std::printf("  wrong HTTP proxy password (plain http): status %d\n", w.status);
        clearReports();
        s = rawConnect("origin.test", err);
        CHECK(s == INVALID_SOCKET && lastReported() == Problem::AuthFailed);
        configure(httpAt(hlockedPort));
        clearReports();
        s = rawConnect("origin.test", err);
        CHECK(s == INVALID_SOCKET && lastReported() == Problem::AuthRequired);
    }

    section("dead proxies");
    // A dead proxy, a proxy without an address and the wrong kind: everything fails, nothing reaches the origin.
    for (const Config& c : {socksAt(dead), httpAt(dead), [] {
                                Config n;
                                n.mode = Mode::Socks5;
                                return n;
                            }(), httpAt(openPort) /* a SOCKS5 server spoken to as HTTP */, socksAt(hopenPort)}) {
        clearReports();
        configure(c);
        const int hits = g_originHits;
        const Got plain = cget(originUrl("origin.test", "/leak"));
        const Got tls = cget("https://origin.test:" + port + "/leak");
        std::string err;
        const SOCKET raw = rawConnect("127.0.0.1", err, 3000);
        CHECK(plain.status == 0 && tls.status == 0 && raw == INVALID_SOCKET);
        CHECK(g_originHits == hits);
        const Problem p = lastReported();
        CHECK(proxyDown(p));
        std::printf("  %s %s:%u -> problem %d, raw \"%s\"\n", modeName(c.mode), c.host.c_str(), c.port, static_cast<int>(p),
                    err.c_str());
    }
    clearReports();

    section("live changes");
    // Each request takes the setting now (libcurl never reuses a pooled connection made through another proxy).
    // Linux has no bridge to cut old tunnels: long connections watch generation() themselves.
    {
        st::http::networkChanged();
        Config off;
        off.mode = Mode::Off;
        configure(off);
        CHECK(cget(originUrl("127.0.0.1", "/keep1")).status == 200);
        configure(socksAt(openPort));
        const size_t before = open.log.count();
        CHECK(cget(originUrl("origin.test", "/keep2")).status == 200 && open.log.count() == before + 1);
        configure(httpAt(hopenPort));
        const size_t hbefore = hopen.log.count();
        CHECK(cget(originUrl("origin.test", "/keep3")).status == 200 && hopen.log.count() == hbefore + 1 &&
              open.log.count() == before + 1);
        configure(off);
        CHECK(cget(originUrl("127.0.0.1", "/keep4")).status == 200 && hopen.log.count() == hbefore + 1);
        configure(socksAt(openPort));
    }

    section("isLocalHost");
    CHECK(st::http::isLocalHost("nas", true) && st::http::isLocalHost("tv.local", true) && st::http::isLocalHost("10.0.0.1", true));
    CHECK(!st::http::isLocalHost("no-such-name.invalid", true) && !st::http::isLocalHost("www.example.com", true));

    Config sys;
    configure(sys);
    CHECK(mode() == Mode::System && proxyUrl().empty());
    setListener(nullptr);
    section("done");
}
#endif

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "wire") testWire();
#ifdef _WIN32
    if (only.empty() || only == "bridge") testBridge();
#else
    if (only.empty() || only == "bridge" || only == "curl") testCurl();
#endif
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall proxy checks passed\n");
    return 0;
}
