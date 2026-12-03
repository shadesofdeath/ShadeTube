// core/Http on Windows: the shared transport (YoutubeExplode's WinHTTP client per proxy kind) and getLimited() on
// WinHTTP. The platform-neutral part is in Http.cpp.
#include "core/Http.h"

#include "core/HttpInternal.h"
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

using detail::kUserAgent;
using detail::quitting;
using detail::startsWithNoCase;
using YoutubeExplode::Exceptions::OperationCanceledException;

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
    HttpResponse send(const HttpRequest& request, const CancellationToken& ct) override {
        // cancelAll: a read is not started any more (one under way finishes: YoutubeExplode's WinHTTP client has no
        // way in).
        if (quitting() && detail::readOnly(request.method)) throw OperationCanceledException();
        return pick()->send(request, ct);
    }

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

// WinHTTP notices a network change by itself (its pooled connections fail over at once).
void networkChanged() {}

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
        if (quitting()) throw OperationCanceledException();
        const std::wstring wide = toWide(url);
        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof parts;
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = parts.dwSchemeLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.lpszHostName || !parts.dwHostNameLength ||
            (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS))
            throw std::runtime_error(hop == 0 ? "invalid URL" : "invalid redirect");
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        if (limits.allowUrl && !limits.allowUrl(url)) {
            if (quitting()) throw OperationCanceledException();   // the check gave up on the name's lookup
            throw RefusedUrl(std::format("{}{} refused", hop == 0 ? "" : "redirect to ", toUtf8(host)));
        }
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
        if (quitting()) throw OperationCanceledException();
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
            if (quitting()) throw OperationCanceledException();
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
