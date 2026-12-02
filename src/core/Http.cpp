#include "core/Http.h"

#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <mutex>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")

namespace st::http {

namespace {

constexpr char kUserAgent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0 Safari/537.36 ShadeTube/0.1";

bool startWinsock() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ok;
}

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

struct Handle {
    HINTERNET h;
    explicit Handle(HINTERNET handle) : h(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
    operator HINTERNET() const { return h; }
};

// SHADETUBE_OFFLINE: a proxy whose name never resolves (".invalid", RFC 6761), so every request fails the way it does
// on a PC without a connection: at the name lookup.
constexpr char kDeadProxy[] = "http://shadetube-offline.invalid:9";

// The app-wide proxy (core/Proxy): a session per kind, the one for the setting now.
HINTERNET limitedSession() {
    if (simulatedOffline()) {
        static const HINTERNET dead = WinHttpOpen(toWide(kUserAgent).c_str(), WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                                                  toWide(kDeadProxy + 7).c_str(), WINHTTP_NO_PROXY_BYPASS, 0);
        return dead;
    }
    static proxy::SessionSet sessions(toWide(kUserAgent));
    return static_cast<HINTERNET>(sessions.get());
}

// YoutubeExplode's transport, one client per proxy kind (each its own WinHTTP session and connection pool), picked per
// request: a change of the setting applies to the next request.
class ProxiedClient final : public YoutubeExplode::Http::IHttpClient {
public:
    HttpResponse send(const HttpRequest& request, const CancellationToken& ct) override { return pick()->send(request, ct); }

private:
    std::shared_ptr<IHttpClient> pick() {
        const auto kind = proxy::sessionKind();
        std::lock_guard lock(m_);
        auto& c = clients_[static_cast<int>(kind)];
        if (!c) {
            YoutubeExplode::Http::HttpClientOptions o;
            o.timeout = std::chrono::seconds(20);
            if (kind == proxy::SessionKind::None) o.proxy = "direct";
            else if (kind == proxy::SessionKind::Bridge) o.proxy = toUtf8(proxy::bridgeProxyName());
            c = YoutubeExplode::Http::createDefaultHttpClient(o);
        }
        return c;
    }
    std::mutex m_;
    std::shared_ptr<IHttpClient> clients_[3];
};

std::wstring queryHeader(HINTERNET req, DWORD info) {
    DWORD size = 0;
    WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) return {};
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &size, WINHTTP_NO_HEADER_INDEX)) return {};
    value.resize(size / sizeof(wchar_t));
    return value;
}

} // namespace

bool simulatedOffline() {
    static const bool offline = [] {
        wchar_t v[8] = {};
        const bool on = GetEnvironmentVariableW(L"SHADETUBE_OFFLINE", v, 8) > 0 && v[0] == L'1';
        if (on) ST_LOG_WARN("http", "SHADETUBE_OFFLINE: every request of the shared transport fails as if offline");
        return on;
    }();
    return offline;
}

std::shared_ptr<YoutubeExplode::Http::IHttpClient> client() {
    static const std::shared_ptr<YoutubeExplode::Http::IHttpClient> instance = []() -> std::shared_ptr<YoutubeExplode::Http::IHttpClient> {
        if (simulatedOffline())
            return YoutubeExplode::Http::createDefaultHttpClient({std::chrono::seconds(20), std::string(kDeadProxy), {}});
        return std::make_shared<ProxiedClient>();
    }();
    return instance;
}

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
    if (!startWinsock()) return false;
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = resolve ? 0 : AI_NUMERICHOST;   // numeric: literals only, never a DNS query
    ADDRINFOW* res = nullptr;
    if (GetAddrInfoW(toWide(host).c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    bool local = false;
    for (const ADDRINFOW* p = res; p && !local; p = p->ai_next) local = p->ai_addr && localAddress(p->ai_addr);
    FreeAddrInfoW(res);
    return local;
}

bool isLocalUrl(std::string_view url, bool resolve) {
    // The host exactly as WinHTTP will see it.
    const std::wstring wide = toWide(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.lpszHostName || !parts.dwHostNameLength) return false;
    if (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) return false;
    return isLocalHost(toUtf8(std::wstring_view(parts.lpszHostName, parts.dwHostNameLength)), resolve);
}

namespace {
bool startsWithNoCase(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && _strnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}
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

HttpResponse getLimited(const std::string& firstUrl, const Limits& limits, const CancellationToken& ct) {
    using Clock = std::chrono::steady_clock;
    ct.throwIfCancellationRequested();
    const auto deadline = Clock::now() + limits.timeout;
    auto left = [&](const char* stage) -> DWORD {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (ms <= 0) throw std::runtime_error(std::format("{} timed out", stage));
        return static_cast<DWORD>(std::min<long long>(ms, 60000));
    };
    auto failed = [](const char* stage) {
        const DWORD e = GetLastError();
        return std::runtime_error(e == ERROR_WINHTTP_TIMEOUT ? std::format("{} timed out", stage)
                                                             : std::format("{} failed (WinHTTP {})", stage, e));
    };
    if (!limitedSession()) throw std::runtime_error("WinHTTP unavailable");

    // Redirects are followed by this loop (WinHTTP's own following is off): each target is checked before a request
    // goes to it, which WinHTTP's automatic redirects never allowed (a public favicon or feed answering 302 to
    // http://192.168.1.1/... made a request into the user's network).
    std::string url = firstUrl;
    for (int hop = 0;; ++hop) {
        const std::wstring wide = toWide(url);
        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof parts;
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = parts.dwSchemeLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.lpszHostName || !parts.dwHostNameLength ||
            (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS))
            throw std::runtime_error(hop == 0 ? "invalid URL" : "invalid redirect");
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        if (limits.allowUrl && !limits.allowUrl(url))
            throw RefusedUrl(std::format("{}{} refused", hop == 0 ? "" : "redirect to ", toUtf8(host)));
        std::wstring path(parts.lpszUrlPath ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : std::wstring{});
        if (parts.lpszExtraInfo) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
        if (path.empty()) path = L"/";
        const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;

        Handle con(WinHttpConnect(limitedSession(), host.c_str(), parts.nPort, 0));
        if (!con) throw failed("connect");
        Handle req(WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                      secure ? WINHTTP_FLAG_SECURE : 0));
        if (!req) throw failed("open");
        DWORD t = left("connect");
        WinHttpSetTimeouts(req, static_cast<int>(t), static_cast<int>(t), static_cast<int>(t), static_cast<int>(t));
        DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof features);
        DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;   // sends Accept-Encoding; the cap counts decompressed bytes
        WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);
        // Wikimedia (artist photos from Commons via Wikidata) answers a browser-like agent from a non-browser with HTTP
        // 429: its User-Agent policy wants the client named, as MusicBrainz does (musicbrainz/Net). Every hop on its
        // hosts gets the header (the redirect to upload.wikimedia.org too).
        auto endsWith = [&host](std::wstring_view s) {
            return host.size() >= s.size() && _wcsicmp(host.c_str() + host.size() - s.size(), s.data()) == 0;
        };
        if (endsWith(L"wikimedia.org") || endsWith(L"wikipedia.org") || endsWith(L"wikidata.org"))
            WinHttpAddRequestHeaders(req, L"User-Agent: ShadeTube/0.11 ( https://github.com/shadesofdeath/ShadeTube )", static_cast<DWORD>(-1),
                                     WINHTTP_ADDREQ_FLAG_REPLACE | WINHTTP_ADDREQ_FLAG_ADD);
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) throw failed("send");
        if (!WinHttpReceiveResponse(req, nullptr)) throw failed("receive");

        HttpResponse response;
        DWORD status = 0, statusSize = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                            &statusSize, WINHTTP_NO_HEADER_INDEX);
        response.statusCode = static_cast<int>(status);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            // As WinHTTP's default policy did: never from https down to plain http (that answer comes back as it is).
            std::string next = resolveUrl(url, toUtf8(queryHeader(req, WINHTTP_QUERY_LOCATION)));
            if (!next.empty() && !(secure && startsWithNoCase(next, "http://"))) {
                if (hop >= kMaxRedirects) throw std::runtime_error("too many redirects");
                url = std::move(next);
                continue;
            }
        }
        const std::string type = toUtf8(queryHeader(req, WINHTTP_QUERY_CONTENT_TYPE));
        response.headers.emplace_back("Content-Type", type);
        if (!response.isSuccessStatusCode()) return response;
        if (limits.accept && !limits.accept(type)) throw std::runtime_error(std::format("unexpected content type \"{}\"", type));
        if (const std::wstring len = queryHeader(req, WINHTTP_QUERY_CONTENT_LENGTH);
            !len.empty() && _wtoi64(len.c_str()) > static_cast<int64_t>(limits.maxBytes))
            throw std::runtime_error("response too large");

        char buf[16384];
        for (;;) {
            ct.throwIfCancellationRequested();
            t = left("read");
            WinHttpSetOption(req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &t, sizeof t);
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(req, &available)) throw failed("read");
            if (available == 0) break;
            DWORD got = 0;
            if (!WinHttpReadData(req, buf, std::min(available, static_cast<DWORD>(sizeof buf)), &got)) throw failed("read");
            if (got == 0) break;
            if (response.body.size() + got > limits.maxBytes) throw std::runtime_error("response too large");
            response.body.append(buf, got);
        }
        return response;
    }
}

} // namespace st::http
