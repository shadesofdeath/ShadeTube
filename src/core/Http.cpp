// The platform-neutral part of core/Http: the request helpers on the shared transport, URL encoding / resolution and
// the local-address rules of untrusted URLs. The transport and getLimited() live in Http_win.cpp (WinHTTP) and
// Http_linux.cpp (libcurl).
#include "core/Http.h"

#include "core/HttpInternal.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>

namespace st::http {

namespace detail {
const char kUserAgent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0 Safari/537.36 ShadeTube/0.1";

bool startsWithNoCase(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        if (lower(s[i]) != lower(prefix[i])) return false;
    }
    return true;
}

std::atomic<bool> g_quitting{false};

bool readOnly(std::string_view method) {
    return method.empty() || (method.size() == 3 && startsWithNoCase(method, "GET")) ||
           (method.size() == 4 && startsWithNoCase(method, "HEAD"));
}
} // namespace detail

void cancelAll() { detail::g_quitting.store(true); }

namespace {

using detail::kUserAgent;
using detail::startsWithNoCase;

#ifdef _WIN32
bool startWinsock() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ok;
}

#endif

// An IPv4 address (host byte order) outside the public internet.
bool localIpv4(uint32_t a) {
    const uint32_t b0 = a >> 24, b1 = (a >> 16) & 0xFF, b2 = (a >> 8) & 0xFF;
    return b0 == 0 || b0 == 10 || b0 == 127 ||          // "this network", RFC 1918, loopback
           (b0 == 100 && (b1 & 0xC0) == 64) ||           // shared address space (CGNAT)
           (b0 == 169 && b1 == 254) ||                   // link-local
           (b0 == 172 && (b1 & 0xF0) == 16) ||           // RFC 1918
           (b0 == 192 && b1 == 168) ||                   // RFC 1918
           (b0 == 192 && b1 == 0 && b2 == 0) ||          // IETF protocol assignments
           (b0 == 198 && (b1 & 0xFE) == 18) ||           // benchmarking
           b0 >= 224;                                    // multicast, reserved, broadcast
}

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

bool localAddress(const sockaddr* sa) {
    if (sa->sa_family == AF_INET) return localIpv4(ntohl(reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr));
    if (sa->sa_family != AF_INET6) return true;
    const uint8_t* b = reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr.s6_addr;
    const auto zero = [&](int from, int to) { return std::all_of(b + from, b + to, [](uint8_t v) { return v == 0; }); };
    if (zero(0, 12)) return localIpv4(be32(b + 12));                                         // ::, ::1, IPv4-compatible
    if (zero(0, 10) && b[10] == 0xFF && b[11] == 0xFF) return localIpv4(be32(b + 12));       // IPv4-mapped
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B && zero(4, 12)) return localIpv4(be32(b + 12));   // NAT64
    if (b[0] == 0x20 && b[1] == 0x02) return localIpv4(be32(b + 2));                         // 6to4
    return (b[0] & 0xFE) == 0xFC ||                    // unique local
           (b[0] == 0xFE && (b[1] & 0x80) == 0x80) ||  // link-local, site-local
           b[0] == 0xFF;                               // multicast
}

// Whether `host`'s addresses include a local one: 1 yes, 0 no, -1 no answer. `numeric`: literals only, never a DNS
// query.
int lookupLocal(const std::string& host, bool numeric) {
#ifdef _WIN32
    if (!startWinsock()) return -1;
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = numeric ? AI_NUMERICHOST : 0;
    ADDRINFOW* res = nullptr;
    if (GetAddrInfoW(toWide(host).c_str(), nullptr, &hints, &res) != 0 || !res) return -1;
    bool local = false;
    for (const ADDRINFOW* p = res; p && !local; p = p->ai_next) local = p->ai_addr && localAddress(p->ai_addr);
    FreeAddrInfoW(res);
#else
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
#ifdef AI_IDN
    hints.ai_flags = numeric ? AI_NUMERICHOST : AI_IDN;
#else
    hints.ai_flags = numeric ? AI_NUMERICHOST : 0;   // Android's resolver has no IDN flag
#endif   // names as the resolver of curl looks them up (IDN encoded)
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return -1;
    bool local = false;
    for (const addrinfo* p = res; p && !local; p = p->ai_next) local = p->ai_addr && localAddress(p->ai_addr);
    freeaddrinfo(res);
#endif
    return local ? 1 : 0;
}

// A name's lookup asks the DNS server, which may keep it for many seconds, and getaddrinfo cannot be interrupted: it
// runs on a thread of its own, which the caller stops waiting for once the app quits (cancelAll; the thread then ends
// by itself). nullopt: given up.
std::optional<int> lookupName(const std::string& host) {
    struct Lookup {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        int result = -1;
    };
    auto lookup = std::make_shared<Lookup>();
    try {
        std::thread([lookup, host] {
            const int result = lookupLocal(host, false);
            std::lock_guard lock(lookup->mutex);
            lookup->result = result;
            lookup->done = true;
            lookup->cv.notify_all();
        }).detach();
    } catch (const std::system_error&) {
        return lookupLocal(host, false);   // no thread to be had: here then
    }
    std::unique_lock lock(lookup->mutex);
    while (!lookup->done) {
        if (detail::quitting()) return std::nullopt;
        lookup->cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    return lookup->result;
}

} // namespace

static void addDefaultHeaders(HttpRequest& r) {
    if (!r.hasHeader("User-Agent")) r.headers.emplace_back("User-Agent", kUserAgent);
    if (!r.hasHeader("Accept-Encoding")) r.headers.emplace_back("Accept-Encoding", "gzip, deflate");
}

HttpResponse send(HttpRequest request, const CancellationToken& ct) {
    addDefaultHeaders(request);
    return client()->send(request, ct);
}

HttpResponse get(std::string url, Headers headers, const CancellationToken& ct) {
    HttpRequest r;
    r.url = std::move(url);
    r.headers = std::move(headers);
    return send(std::move(r), ct);
}

HttpResponse postForm(std::string url, const std::vector<std::pair<std::string, std::string>>& form, Headers headers,
                      const CancellationToken& ct) {
    HttpRequest r;
    r.method = "POST";
    r.url = std::move(url);
    r.headers = std::move(headers);
    r.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
    r.body = formEncode(form);
    return send(std::move(r), ct);
}

std::string urlEncode(std::string_view s) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

std::string formEncode(const std::vector<std::pair<std::string, std::string>>& form) {
    std::string body;
    for (const auto& [k, v] : form) {
        if (!body.empty()) body.push_back('&');
        body += urlEncode(k);
        body.push_back('=');
        body += urlEncode(v);
    }
    return body;
}

// ---- untrusted URLs -------------------------------------------------------------------------------------------------

bool isLocalHost(std::string_view hostIn, bool resolve) {
    std::string host(hostIn);
    for (char& c : host)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return false;
    if (host == "localhost" || host.ends_with(".localhost")) return true;
    if (host.find('%') != std::string::npos) return true;   // an IPv6 address with a zone: only ever link-local
    // Through a proxy the names are the proxy's to resolve: no DNS query on this PC (it would leak where we go). The
    // LAN's own names (no dot, .local, .lan...) count as local then.
    if (resolve && proxy::named()) {
        if (proxy::isLocalName(host)) return true;
        resolve = false;
    }
    // A literal is read here; only a name goes to the resolver.
    if (const int literal = lookupLocal(host, true); literal >= 0 || !resolve) return literal == 1;
    const std::optional<int> named = detail::quitting() ? std::nullopt : lookupName(host);
    return named ? *named == 1 : true;   // given up (the app quits): as local, so that nothing is sent
}

namespace {
bool httpUrl(std::string_view url) { return startsWithNoCase(url, "http://") || startsWithNoCase(url, "https://"); }
} // namespace

bool publicUrl(std::string_view url) { return httpUrl(url) && !isLocalUrl(url, true); }

std::string resolveUrl(const std::string& base, std::string_view ref) {
    while (!ref.empty() && (ref.front() == ' ' || ref.front() == '\t')) ref.remove_prefix(1);
    while (!ref.empty() && (ref.back() == ' ' || ref.back() == '\t' || ref.back() == '\r' || ref.back() == '\n')) ref.remove_suffix(1);
    if (ref.empty()) return {};
    const size_t colon = ref.find(':');
    const size_t firstSep = ref.find_first_of("/?#");
    if (colon != std::string_view::npos && (firstSep == std::string_view::npos || colon < firstSep)) return std::string(ref);   // absolute
    const size_t schemeEnd = base.find("://");
    if (schemeEnd == std::string::npos) return std::string(ref);
    if (ref.starts_with("//")) return base.substr(0, schemeEnd + 1) + std::string(ref);
    const size_t pathStart = base.find('/', schemeEnd + 3);
    const size_t originEnd = pathStart == std::string::npos ? base.find_first_of("?#", schemeEnd + 3) : pathStart;
    const std::string origin = base.substr(0, originEnd);
    std::string basePath = pathStart == std::string::npos ? "/" : base.substr(pathStart);
    basePath = basePath.substr(0, basePath.find_first_of("?#"));
    if (ref.starts_with("?")) return origin + basePath + std::string(ref);
    const std::string path = ref.starts_with("/") ? std::string(ref) : basePath.substr(0, basePath.rfind('/') + 1) + std::string(ref);
    // Dot segments of the path go (the query is left alone).
    const size_t q = path.find_first_of("?#");
    std::string_view rest = std::string_view(path).substr(0, q == std::string::npos ? path.size() : q);
    const bool trailing = rest.ends_with("/") || rest.ends_with("/.") || rest.ends_with("/..");
    std::vector<std::string_view> segments;
    while (!rest.empty()) {
        const size_t slash = rest.find('/');
        const std::string_view seg = rest.substr(0, slash);
        rest = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash + 1);
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            if (!segments.empty()) segments.pop_back();
            continue;
        }
        segments.push_back(seg);
    }
    std::string out = origin;
    for (const auto& s : segments) (out += '/') += s;
    if (segments.empty() || trailing) out += '/';
    return out + (q == std::string::npos ? std::string() : path.substr(q));
}

} // namespace st::http
