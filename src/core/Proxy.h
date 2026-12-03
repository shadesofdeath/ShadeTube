#pragma once
// App-wide proxy (Ayarlar › Bağlantılar › Proxy; app/ProxySettings keeps the setting and the DPAPI-encrypted password).
//
// Modes: Sistem (the default: WinHTTP's automatic proxy, i.e. Windows' own setting, as before), Kapalı (always
// direct), HTTP and SOCKS5 (a server of the user's, an optional user name / password, optional "Yerel adresleri atla").
//
// With HTTP or SOCKS5 every WinHTTP request of the app goes to a small in-process bridge: an HTTP proxy on 127.0.0.1
// (an ephemeral port; only this process and its own child processes, i.e. the Spotify login's WebView2, may use it)
// that opens each connection through the real proxy: CONNECT with Basic credentials for an HTTP proxy, the SOCKS5
// handshake for a SOCKS5 one (names are sent to the proxy and resolved there, as socks5h: no DNS query on this PC).
// Plain-HTTP requests go to an HTTP proxy in absolute form, to a SOCKS5 one through a tunnel. With "Yerel adresleri
// atla" a target of this PC or its LAN (isLocalName: judged without DNS) is connected directly. WinHTTP has no SOCKS
// of its own; this way neither the kind nor the credentials matter to the many WinHTTP sessions (the shared transport,
// YoutubeExplode, audio and video streams, radio, podcasts, listen together) or to WebView2.
//
// Nothing ever falls back to a direct connection: when the proxy can't be reached, refuses the credentials or answers
// something else, the bridge answers 502 and the request fails; the listener (setListener) says why.
//
// Live: configure() applies to the next request (the sessions below are picked per request). Long connections
// (streams, listen together) watch generation() and reconnect; the bridge cuts the tunnels it opened for an older
// setting (keep-alive connections would otherwise go on through the previous proxy).
#include "core/ProxyProtocol.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace st::proxy {

enum class Mode { System, Off, Http, Socks5 };
const char* modeName(Mode m);                        // "system" | "off" | "http" | "socks5"
std::optional<Mode> parseMode(std::string_view s);

struct Config {
    Mode mode = Mode::System;
    std::string host;
    uint16_t port = 0;
    std::string user, password;
    bool bypassLocal = false;
    bool named() const { return mode == Mode::Http || mode == Mode::Socks5; }
    bool usable() const { return !named() || (!host.empty() && port != 0); }
    bool operator==(const Config&) const = default;
};

// Any thread. A named mode without a host or port is kept as it is: every request then fails (never direct).
void configure(Config config);
Config current();
Mode mode();
bool named();               // HTTP or SOCKS5 now
uint64_t generation();      // changes with every configure() that changes anything

#ifdef _WIN32
// WinHTTP. A session's proxy is fixed when it is opened (WinHTTP refuses WINHTTP_OPTION_PROXY on sessions and requests
// of the automatic kind), so each kind gets its own session: Automatic for Sistem (Windows' setting; the default proxy
// before Windows 8.1), None for Kapalı, Bridge for HTTP / SOCKS5 (the bridge as a named proxy; an unreachable name if
// it could not start, so requests fail instead of going direct).
enum class SessionKind { Automatic, None, Bridge };
SessionKind sessionKind();                                   // for the setting now
void* openSession(const wchar_t* agent, unsigned long flags = 0, SessionKind kind = sessionKind());   // HINTERNET
std::wstring bridgeProxyName();                              // "127.0.0.1:<port>" (starts the bridge)

// Sessions of a module-wide user (the shared transport, backup servers, radio, podcasts): one per kind, opened on
// first use with `setup` (timeouts, HTTP/2, a status callback...) and kept for the process (requests of an older
// setting may still run on one). get() is the one for the setting now: requests made on it after a change follow it.
// Thread-safe. Per-connection users open their own with openSession() and reopen it when generation() changes.
class SessionSet {
public:
    explicit SessionSet(std::wstring agent, unsigned long flags = 0, std::function<void(void* session)> setup = {});
    void* get();   // HINTERNET; nullptr when WinHttpOpen failed
private:
    std::wstring agent_;
    unsigned long flags_;
    std::function<void(void*)> setup_;
    std::mutex m_;
    void* sessions_[3] = {};
};

// A TCP connection to host:port the way the setting says, for code that speaks a protocol itself (Shoutcast's "ICY"
// status line): through the proxy (CONNECT / SOCKS5; directly for a local target with "Yerel adresleri atla"), or
// directly for Sistem / Kapalı. Blocking, at most `timeoutMs`; `cancelEvent` (a HANDLE, may be null) aborts it.
// Returns the SOCKET (blocking mode), or ~0 (INVALID_SOCKET) with `error` set.
uintptr_t openConnection(const std::string& host, uint16_t port, int timeoutMs, void* cancelEvent, std::string& error);

// Command-line arguments for a Chromium browser (WebView2's AdditionalBrowserArguments): "" for Sistem,
// "--no-proxy-server" for Kapalı, the bridge as its HTTP proxy for HTTP / SOCKS5 (with local name resolution, DNS over
// HTTPS and non-proxied WebRTC UDP turned off: they would go past the proxy).
std::wstring browserArguments();
#else
// Linux: libcurl speaks HTTP and SOCKS5 proxies itself (CONNECT, Basic credentials, socks5h: names resolved by the
// proxy), so there is no bridge. applyToCurl() sets a curl easy handle (CURL*) up for the setting now:
//   Sistem   the environment's proxy (http_proxy / https_proxy / all_proxy / no_proxy, as libcurl reads them), else
//            GNOME's (org.gnome.system.proxy, manual mode) when the desktop has one;
//   Kapalı   no proxy at all (not even the environment's);
//   HTTP / SOCKS5  that server with the user name / password; "Yerel adresleri atla" = local names and literals direct
//            (CURLOPT_NOPROXY with the same rules as isLocalName); without it every target goes to the proxy.
// A named mode without a host or port gets a proxy that cannot resolve: requests fail, never go direct. Call it for
// every request (it picks up a change of the setting), with the request's URL (a dotless LAN name with "Yerel
// adresleri atla" is judged from it; the suffixes and address ranges also go to CURLOPT_NOPROXY for redirects); any
// thread. Returns whether the transfer goes through a proxy: the named one (not for a local target bypassed), the
// environment's or GNOME's (Sistem); false for Kapalı and direct targets.
bool applyToCurl(void* curl, std::string_view url);
// After a transfer on a handle set up by applyToCurl (or http::prepareCurl), with curl_easy_perform's CURLcode: tells
// the listener when a named proxy was the problem (the problems the Windows bridge reports: unreachable, refused
// credentials, a wrong answer...), or clears lastProblem() when it did its part. Sistem / Kapalı and targets that went
// direct report nothing. Any thread.
void reportCurl(void* curl, int code);

// A TCP connection to host:port the way the setting says (see the Windows openConnection): through the proxy (CONNECT /
// SOCKS5; directly for a local target with "Yerel adresleri atla"), or directly. Blocking, at most `timeoutMs`;
// `cancel` (may be null) aborts it when it becomes true. Returns a connected socket fd in blocking mode (the caller
// closes it), or -1 with `error` set.
int openConnection(const std::string& host, uint16_t port, int timeoutMs, const std::atomic<bool>* cancel,
                   std::string& error);

// Arguments a browser engine would need: none on Linux (WebKitGTK takes a WebKitNetworkProxySettings; see
// proxyUrl()). The proxy as one URL for such APIs: "" = the system's, "direct" = none, else
// "http://user:pass@host:port" / "socks5h://..." (credentials percent-encoded).
std::string proxyUrl();
#endif

// Why a connection through the proxy failed. Unusable .. Protocol mean the proxy itself is the problem; Refused is
// the proxy (or a bypassed target) refusing one target.
enum class Problem { None, Unusable, NameNotFound, Unreachable, Timeout, AuthRequired, AuthFailed, Protocol, Refused };
struct Report {
    Problem problem = Problem::None;
    std::string detail;     // English, technical (logs); never contains the password
};
bool proxyDown(Problem p);  // a problem of the proxy itself (everything fails), not of one target

// Called on a bridge thread for every connection the proxy failed (proxyDown problems only); marshal it yourself.
void setListener(std::function<void(const Report&)> listener);
Report lastProblem();       // the most recent proxyDown problem since the last success ("" once one succeeded)

// "Bağlantıyı test et" (worker threads, blocking): with HTTP / SOCKS5 first a tunnel to www.youtube.com:443 through
// the proxy (the handshake's own error), then an HTTPS request the way every request goes now (WinHTTP, the bridge,
// TLS end to end). `status` is the HTTP status of that request, `ms` the time it all took.
struct TestResult {
    bool ok = false;
    Report report;          // why not
    int status = 0;
    int ms = 0;
};
TestResult test(int timeoutMs = 15000);

#ifdef _WIN32
// Tests: the bridge's port (started if needed; 0 = it could not start).
uint16_t bridgePort();
#endif

} // namespace st::proxy
