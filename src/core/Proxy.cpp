#include "core/Proxy.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/Utf.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "winhttp.lib")

namespace st::proxy {

namespace {

constexpr char kTag[] = "proxy";
using Clock = std::chrono::steady_clock;

// Where requests go when the bridge could not start: a name that never resolves (RFC 6761), so they fail.
constexpr wchar_t kUnavailable[] = L"shadetube-proxy-unavailable.invalid:9";

// ---- state ------------------------------------------------------------------------------------------------------

struct State {
    std::mutex m;
    Config config;
    std::function<void(const Report&)> listener;
    Report last;
};

State& state() {
    static State* s = new State;   // never destroyed: bridge threads may still read it at exit
    return *s;
}

std::atomic<int> g_mode{static_cast<int>(Mode::System)};
std::atomic<uint64_t> g_generation{1};

bool startWinsock() {
    static const bool ok = [] {
        WSADATA d{};
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
}

void reportProblem(const Report& r) {
    if (r.problem == Problem::None) return;
    ST_LOG_WARN(kTag, "{}", r.detail);
    if (!proxyDown(r.problem)) return;
    std::function<void(const Report&)> listener;
    {
        auto& s = state();
        std::lock_guard lock(s.m);
        s.last = r;
        listener = s.listener;
    }
    if (listener) listener(r);
}

void reportSuccess() {
    auto& s = state();
    std::lock_guard lock(s.m);
    s.last = {};
}

// ---- sockets ----------------------------------------------------------------------------------------------------

struct Sock {
    SOCKET s = INVALID_SOCKET;
    Sock() = default;
    explicit Sock(SOCKET v) : s(v) {}
    Sock(Sock&& o) noexcept : s(std::exchange(o.s, INVALID_SOCKET)) {}
    Sock& operator=(Sock&& o) noexcept {
        if (this != &o) {
            reset();
            s = std::exchange(o.s, INVALID_SOCKET);
        }
        return *this;
    }
    ~Sock() { reset(); }
    void reset() {
        if (s != INVALID_SOCKET) closesocket(s);
        s = INVALID_SOCKET;
    }
    SOCKET release() { return std::exchange(s, INVALID_SOCKET); }
    explicit operator bool() const { return s != INVALID_SOCKET; }
};

struct Deadline {
    Clock::time_point at;
    HANDLE cancel = nullptr;
    bool cancelled() const { return cancel && WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0; }
    long long left() const { return std::chrono::duration_cast<std::chrono::milliseconds>(at - Clock::now()).count(); }
};

// 1 = ready, 0 = timed out, -1 = cancelled, -2 = error. `write`: writable (or the connect finished / failed).
int waitSocket(SOCKET s, bool write, const Deadline& d) {
    for (;;) {
        if (d.cancelled()) return -1;
        const long long left = d.left();
        if (left <= 0) return 0;
        const long long slice = d.cancel ? std::min<long long>(left, 100) : left;
        fd_set rw, ex;
        FD_ZERO(&rw);
        FD_ZERO(&ex);
        FD_SET(s, &rw);
        FD_SET(s, &ex);
        timeval tv{static_cast<long>(slice / 1000), static_cast<long>((slice % 1000) * 1000)};
        const int r = select(0, write ? nullptr : &rw, write ? &rw : nullptr, &ex, &tv);
        if (r > 0) return 1;
        if (r < 0) return -2;
    }
}

bool sendAll(SOCKET s, const void* data, size_t size, const Deadline& d) {
    const char* p = static_cast<const char*>(data);
    while (size > 0) {
        if (waitSocket(s, true, d) != 1) return false;
        const int n = send(s, p, static_cast<int>(std::min<size_t>(size, 1 << 20)), 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return false;
        }
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

// > 0 bytes, 0 = closed, -1 = timed out / cancelled / error.
int recvSome(SOCKET s, void* buf, size_t size, const Deadline& d) {
    for (;;) {
        if (waitSocket(s, false, d) != 1) return -1;
        const int n = recv(s, static_cast<char*>(buf), static_cast<int>(size), 0);
        if (n >= 0) return n;
        if (WSAGetLastError() != WSAEWOULDBLOCK) return -1;
    }
}

bool recvExact(SOCKET s, void* buf, size_t size, const Deadline& d) {
    auto* p = static_cast<char*>(buf);
    while (size > 0) {
        const int n = recvSome(s, p, size, d);
        if (n <= 0) return false;
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

// Reads an HTTP head (up to the empty line) into `buf`; returns its length (0 = closed, timed out or too large).
size_t recvHead(SOCKET s, std::string& buf, const Deadline& d) {
    char chunk[4096];
    for (;;) {
        if (const size_t len = head::length(buf)) return len;
        if (buf.size() > head::kMaxHead) return 0;
        const int n = recvSome(s, chunk, sizeof chunk, d);
        if (n <= 0) return 0;
        buf.append(chunk, static_cast<size_t>(n));
    }
}

std::string where(const std::string& host, uint16_t port) { return authority(Target{host, port}); }

// A connected TCP socket to host:port (every address in turn; IPv6 and IPv4), in blocking mode.
Sock connectTcp(const std::string& host, uint16_t port, const Deadline& d, Report& why, bool proxyItself) {
    const Problem unreachable = proxyItself ? Problem::Unreachable : Problem::Refused;
    const std::string what = proxyItself ? "proxy " + where(host, port) : where(host, port);
    if (!startWinsock()) {
        why = {unreachable, "Winsock unavailable"};
        return {};
    }
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    ADDRINFOW* res = nullptr;
    const std::wstring service = std::to_wstring(port);
    if (const int e = GetAddrInfoW(toWide(host).c_str(), service.c_str(), &hints, &res); e != 0 || !res) {
        why = {proxyItself ? Problem::NameNotFound : Problem::Refused, std::format("{}: name not found ({})", what, e)};
        return {};
    }
    int lastError = 0;
    bool timedOut = false;
    for (const ADDRINFOW* a = res; a; a = a->ai_next) {
        if (d.cancelled()) break;
        Sock s(WSASocketW(a->ai_family, a->ai_socktype, a->ai_protocol, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT));
        if (!s) continue;
        u_long nonBlocking = 1;
        ioctlsocket(s.s, FIONBIO, &nonBlocking);
        if (::connect(s.s, a->ai_addr, static_cast<int>(a->ai_addrlen)) == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
            lastError = WSAGetLastError();
            continue;
        }
        // The rest of the time, shared by the addresses left (at least 3 s each).
        int left = 0;
        for (const ADDRINFOW* b = a; b; b = b->ai_next) ++left;
        Deadline step = d;
        if (left > 1) step.at = std::min(d.at, Clock::now() + std::max(std::chrono::milliseconds(3000), std::chrono::milliseconds(d.left() / left)));
        const int w = waitSocket(s.s, true, step);
        if (w == 1) {
            int err = 0, len = sizeof err;
            getsockopt(s.s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
            if (err == 0) {
                nonBlocking = 0;
                ioctlsocket(s.s, FIONBIO, &nonBlocking);
                BOOL noDelay = TRUE;
                setsockopt(s.s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
                FreeAddrInfoW(res);
                return s;
            }
            lastError = err;
        } else if (w == 0) {
            timedOut = true;
        } else {
            break;
        }
    }
    FreeAddrInfoW(res);
    if (d.cancelled()) why = {unreachable, what + ": cancelled"};
    else if (timedOut && lastError == 0) why = {proxyItself ? Problem::Timeout : Problem::Refused, what + ": no answer (timed out)"};
    else why = {unreachable, std::format("{}: cannot connect ({})", what, lastError == WSAECONNREFUSED ? std::string("refused") : std::to_string(lastError))};
    return {};
}

// ---- handshakes -------------------------------------------------------------------------------------------------

bool socksHandshake(SOCKET s, const Config& c, const Target& t, const Deadline& d, Report& why) {
    const std::string proxy = "SOCKS5 proxy " + where(c.host, c.port);
    auto io = [&](const char* stage) {
        why = {d.cancelled() ? Problem::Unreachable : Problem::Protocol,
               std::format("{}: no {} (closed or timed out: is it a SOCKS5 proxy?)", proxy, stage)};
        return false;
    };
    const auto hello = socks5::greeting(!c.user.empty());
    if (!sendAll(s, hello.data(), hello.size(), d)) return io("greeting");
    uint8_t m[2];
    // A SOCKS5 server answers the greeting at once; something else (an HTTP proxy) waits for more and would hold the
    // request for the whole deadline.
    const Deadline greetingDeadline{std::min(d.at, Clock::now() + std::chrono::seconds(6)), d.cancel};
    if (!recvExact(s, m, 2, greetingDeadline)) return io("method answer");
    switch (socks5::method(m[0], m[1])) {
    case socks5::Method::None: break;
    case socks5::Method::Password: {
        if (c.user.empty()) {
            why = {Problem::AuthRequired, proxy + ": wants a user name and password"};
            return false;
        }
        const auto req = socks5::passwordRequest(c.user, c.password);
        if (!req) {
            why = {Problem::AuthFailed, proxy + ": user name or password longer than 255 bytes"};
            return false;
        }
        if (!sendAll(s, req->data(), req->size(), d)) return io("authentication");
        uint8_t a[2];
        if (!recvExact(s, a, 2, d)) {
            why = {Problem::AuthFailed, proxy + ": closed the connection at the user name / password"};
            return false;
        }
        if (!socks5::passwordAccepted(a[0], a[1])) {
            why = {Problem::AuthFailed, proxy + ": user name or password refused"};
            return false;
        }
        break;
    }
    case socks5::Method::Refused:
        why = c.user.empty() ? Report{Problem::AuthRequired, proxy + ": accepts no connection without a user name and password"}
                             : Report{Problem::AuthFailed, proxy + ": accepts none of our authentication methods"};
        return false;
    case socks5::Method::Invalid:
        why = {Problem::Protocol, std::format("{}: unexpected answer {:02x} {:02x} (is it a SOCKS5 proxy?)", proxy, m[0], m[1])};
        return false;
    }
    const auto req = socks5::connectRequest(t);
    if (!req) {
        why = {Problem::Refused, "target name too long for SOCKS5"};
        return false;
    }
    if (!sendAll(s, req->data(), req->size(), d)) return io("connect answer");
    uint8_t r[262];
    if (!recvExact(s, r, 2, d)) return io("connect answer");
    if (r[0] != 0x05) {
        why = {Problem::Protocol, std::format("{}: unexpected connect answer (version {})", proxy, r[0])};
        return false;
    }
    if (r[1] != 0x00) {
        why = {Problem::Refused, std::format("{} could not connect to {}: {}", proxy, authority(t), socks5::replyText(r[1]))};
        return false;
    }
    if (!recvExact(s, r + 2, 3, d)) return io("connect answer");
    const size_t total = socks5::replyLength(r);
    if (total < 5 || total > sizeof r) {
        why = {Problem::Protocol, proxy + ": malformed connect answer"};
        return false;
    }
    if (!recvExact(s, r + 5, total - 5, d)) return io("connect answer");
    return true;
}

// CONNECT through an HTTP proxy. Bytes after the answer's head (none, normally) are left in `early`.
bool httpConnect(SOCKET s, const Config& c, const Target& t, const Deadline& d, Report& why, std::string& early) {
    const std::string proxy = "HTTP proxy " + where(c.host, c.port);
    const std::string req = head::connectRequest(t, c.user, c.password);
    if (!sendAll(s, req.data(), req.size(), d)) {
        why = {Problem::Unreachable, proxy + ": closed the connection"};
        return false;
    }
    std::string buf;
    const size_t len = recvHead(s, buf, d);
    if (!len) {
        why = {Problem::Protocol, proxy + ": no HTTP answer to CONNECT (closed or timed out: is it an HTTP proxy?)"};
        return false;
    }
    const auto h = head::parseResponse(std::string_view(buf).substr(0, len));
    if (!h) {
        why = {Problem::Protocol, proxy + ": not an HTTP answer to CONNECT (is it an HTTP proxy?)"};
        return false;
    }
    if (h->status == 407) {
        why = c.user.empty() ? Report{Problem::AuthRequired, proxy + ": wants a user name and password (407)"}
                             : Report{Problem::AuthFailed, proxy + ": user name or password refused (407)"};
        return false;
    }
    if (h->status < 200 || h->status > 299) {
        why = {Problem::Refused, std::format("{} refused {}: {} {}", proxy, authority(t), h->status, h->reason)};
        return false;
    }
    early = buf.substr(len);
    return true;
}

// A connection to `t` the way `c` says: through the proxy, or directly (a bypassed local target, Sistem, Kapalı).
Sock openTunnel(const Config& c, const Target& t, const Deadline& d, Report& why, std::string& early) {
    if (!c.named() || (c.bypassLocal && isLocalName(t.host))) return connectTcp(t.host, t.port, d, why, false);
    if (!c.usable()) {
        why = {Problem::Unusable, std::format("{} proxy has no address", c.mode == Mode::Http ? "HTTP" : "SOCKS5")};
        return {};
    }
    Sock s = connectTcp(c.host, c.port, d, why, true);
    if (!s) return {};
    const bool ok = c.mode == Mode::Socks5 ? socksHandshake(s.s, c, t, d, why) : httpConnect(s.s, c, t, d, why, early);
    if (!ok) return {};
    return s;
}

// ---- the bridge -------------------------------------------------------------------------------------------------

// Is the peer of an accepted loopback connection this process or one of its descendants (WebView2's browser and its
// network service)? Other processes and other users' programs may not use the user's proxy credentials through us.
bool fromUs(SOCKET client, uint16_t bridgePort) {
    sockaddr_in peer{};
    int len = sizeof peer;
    if (getpeername(client, reinterpret_cast<sockaddr*>(&peer), &len) != 0 || peer.sin_family != AF_INET) return false;
    ULONG size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    std::vector<uint8_t> buf(size + 4096);
    size = static_cast<ULONG>(buf.size());
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != NO_ERROR) return false;
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    DWORD pid = 0;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwLocalAddr == peer.sin_addr.s_addr && static_cast<uint16_t>(row.dwLocalPort) == peer.sin_port &&
            ntohs(static_cast<uint16_t>(row.dwRemotePort)) == bridgePort) {
            pid = row.dwOwningPid;
            break;
        }
    }
    const DWORD self = GetCurrentProcessId();
    if (pid == self) return true;
    if (pid == 0) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    std::vector<std::pair<DWORD, DWORD>> parents;   // pid -> parent
    PROCESSENTRY32W e{sizeof e};
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) parents.emplace_back(e.th32ProcessID, e.th32ParentProcessID);
    CloseHandle(snap);
    for (int depth = 0; depth < 4 && pid != 0; ++depth) {
        auto it = std::find_if(parents.begin(), parents.end(), [pid](const auto& p) { return p.first == pid; });
        if (it == parents.end()) return false;
        pid = it->second;
        if (pid == self) return true;
    }
    return false;
}

class Bridge {
public:
    static Bridge& get() {
        static Bridge* b = new Bridge;   // lives until the process ends (its threads never stop)
        return *b;
    }
    uint16_t port() {
        std::call_once(started_, [this] { start(); });
        return port_;
    }

private:
    void start() {
        if (!startWinsock()) return;
        Sock l(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT));
        if (!l) return;
        BOOL exclusive = TRUE;
        setsockopt(l.s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        int len = sizeof a;
        if (bind(l.s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0 || listen(l.s, SOMAXCONN) != 0 ||
            getsockname(l.s, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            ST_LOG_ERROR(kTag, "bridge: cannot listen on 127.0.0.1 ({})", WSAGetLastError());
            return;
        }
        listener_ = l.release();
        port_ = ntohs(a.sin_port);
        HANDLE t = CreateThread(nullptr, 64 * 1024, &Bridge::acceptLoop, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!t) {
            ST_LOG_ERROR(kTag, "bridge: no accept thread");
            port_ = 0;
            return;
        }
        CloseHandle(t);
        ST_LOG_INFO(kTag, "bridge listening on 127.0.0.1:{}", port_);
    }

    static DWORD WINAPI acceptLoop(void* self) {
        auto* b = static_cast<Bridge*>(self);
        SetThreadDescription(GetCurrentThread(), L"st-proxy");
        for (;;) {
            SOCKET c = accept(b->listener_, nullptr, nullptr);
            if (c == INVALID_SOCKET) {
                if (WSAGetLastError() == WSAENOTSOCK || WSAGetLastError() == WSAEINVAL) return 0;
                Sleep(50);
                continue;
            }
            auto* job = new std::pair<Bridge*, SOCKET>(b, c);
            HANDLE t = CreateThread(nullptr, 256 * 1024, &Bridge::serveThread, job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
            if (!t) {
                closesocket(c);
                delete job;
                continue;
            }
            CloseHandle(t);
        }
    }

    static DWORD WINAPI serveThread(void* p) {
        std::unique_ptr<std::pair<Bridge*, SOCKET>> job(static_cast<std::pair<Bridge*, SOCKET>*>(p));
        SetThreadDescription(GetCurrentThread(), L"st-proxy-conn");
        Sock client(job->second);
        try {
            job->first->serve(client);
        } catch (const std::exception& e) {
            ST_LOG_WARN(kTag, "bridge connection: {}", e.what());
        } catch (...) {
        }
        return 0;
    }

    static void answer(SOCKET s, int status, const char* reason, const std::string& detail) {
        const std::string r = head::errorResponse(status, reason, detail);
        sendAll(s, r.data(), r.size(), {Clock::now() + std::chrono::seconds(5)});
    }

    void serve(Sock& client) {
        if (!fromUs(client.s, port_)) {
            ST_LOG_WARN(kTag, "bridge: refused a connection from another program");
            return;
        }
        BOOL noDelay = TRUE;
        setsockopt(client.s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
        std::string buf;
        const Deadline headDeadline{Clock::now() + std::chrono::seconds(30)};
        const size_t len = recvHead(client.s, buf, headDeadline);
        if (!len) return;   // WinHTTP closing an idle connection, or junk
        const auto h = head::parseRequest(std::string_view(buf).substr(0, len));
        if (!h) return answer(client.s, 400, "Bad Request", "malformed request");
        std::string rest = buf.substr(len);   // a request body or the first tunnel bytes, already read

        uint64_t generation = 0;
        Config c;
        {
            auto& s = state();
            std::lock_guard lock(s.m);
            c = s.config;
            generation = g_generation.load();
        }
        if (!c.named())
            return answer(client.s, 502, "Bad Gateway", "the proxy setting changed: no proxy is set any more");
        const Deadline d{Clock::now() + std::chrono::seconds(15)};
        Report why;
        std::string early;
        Sock upstream;
        bool rewrite = false;          // plain HTTP: the response head gets "Connection: close"
        bool proxyAnswers = false;     // ... and an HTTP proxy answers it (no answer at all = not an HTTP proxy)
        if (_stricmp(h->method.c_str(), "CONNECT") == 0) {
            const auto t = parseAuthority(h->target);
            if (!t) return answer(client.s, 400, "Bad Request", "malformed CONNECT target");
            upstream = openTunnel(c, *t, d, why, early);
            if (!upstream) {
                reportProblem(why);
                return answer(client.s, 502, "Bad Gateway", why.detail);
            }
            reportSuccess();
            static constexpr char kOk[] = "HTTP/1.1 200 Connection established\r\n\r\n";
            if (!sendAll(client.s, kOk, sizeof kOk - 1, d)) return;
        } else {
            const auto abs = head::parseAbsolute(h->target);
            if (!abs) return answer(client.s, 400, "Bad Request", "only CONNECT and absolute http:// requests");
            std::string out;
            if (c.mode == Mode::Http && !(c.bypassLocal && isLocalName(abs->origin.host))) {
                if (!c.usable()) why = {Problem::Unusable, "HTTP proxy has no address"};
                else upstream = connectTcp(c.host, c.port, d, why, true);
                out = head::forwardRequest(*h, true, c.user, c.password);
                proxyAnswers = true;
            } else {
                upstream = openTunnel(c, abs->origin, d, why, early);
                out = head::forwardRequest(*h, false, {}, {});
            }
            if (!upstream) {
                reportProblem(why);
                return answer(client.s, 502, "Bad Gateway", why.detail);
            }
            if (!sendAll(upstream.s, out.data(), out.size(), d)) return answer(client.s, 502, "Bad Gateway", "upstream closed");
            rewrite = true;
        }
        if (!rest.empty() && !sendAll(upstream.s, rest.data(), rest.size(), d)) return;
        if (!early.empty() && !sendAll(client.s, early.data(), early.size(), d)) return;
        relay(client.s, upstream.s, rewrite, proxyAnswers, c, generation);
    }   // both sockets close here

    // Copies both ways until both sides are done, or until the setting changes (`generation`: the connection is cut,
    // so that keep-alive connections don't go on the old way; WinHTTP reconnects). With `rewrite` the first response
    // head (after any 1xx) coming back is passed through head::forwardResponse; a 407 there is reported like a failed
    // CONNECT. (The sockets are only ever touched by this thread: no shutdown() from another one, which can block.)
    void relay(SOCKET client, SOCKET upstream, bool rewrite, bool proxyAnswers, const Config& c, uint64_t generation) {
        std::vector<char> buf(64 * 1024);
        std::string pending;   // a response head being collected
        const bool oneRequest = rewrite;   // plain HTTP: the connection ends with the response
        bool clientOpen = true, upstreamOpen = true, answered = false;
        // An "HTTP proxy" whose answer is not HTTP (a SOCKS5 server, say): a clear 502 instead of the bytes.
        auto notAProxy = [&](const char* what) {
            const Report why{Problem::Protocol, std::format("HTTP proxy {}: {} (is it an HTTP proxy?)", where(c.host, c.port), what)};
            reportProblem(why);
            answer(client, 502, "Bad Gateway", why.detail);
        };
        while (clientOpen || upstreamOpen) {
            fd_set rd;
            FD_ZERO(&rd);
            if (clientOpen) FD_SET(client, &rd);
            if (upstreamOpen) FD_SET(upstream, &rd);
            timeval tick{0, 200 * 1000};
            const int r = select(0, &rd, nullptr, nullptr, &tick);
            if (r < 0 || g_generation.load() != generation) return;
            if (r == 0) continue;
            const Deadline d{Clock::now() + std::chrono::seconds(60)};
            if (clientOpen && FD_ISSET(client, &rd)) {
                const int n = recv(client, buf.data(), static_cast<int>(buf.size()), 0);
                if (n <= 0) {
                    if (n < 0) return;
                    clientOpen = false;
                    shutdown(upstream, SD_SEND);
                } else if (!sendAll(upstream, buf.data(), static_cast<size_t>(n), d)) {
                    return;
                }
            }
            if (upstreamOpen && FD_ISSET(upstream, &rd)) {
                const int n = recv(upstream, buf.data(), static_cast<int>(buf.size()), 0);
                if (n <= 0) {
                    // (A server that closes with our request unread resets the connection: n < 0.)
                    if (proxyAnswers && !answered) return notAProxy("closed the connection without an answer");
                    if (n < 0) return;
                    upstreamOpen = false;
                    if (proxyAnswers && rewrite) return notAProxy("an incomplete answer");
                    if (!pending.empty()) sendAll(client, pending.data(), pending.size(), d);
                    shutdown(client, SD_SEND);
                    if (oneRequest || !clientOpen) return;
                    continue;
                }
                if (!rewrite) {
                    if (!sendAll(client, buf.data(), static_cast<size_t>(n), d)) return;
                    continue;
                }
                answered = true;
                pending.append(buf.data(), static_cast<size_t>(n));
                while (rewrite) {
                    const std::string_view start = std::string_view(pending).substr(0, 5);
                    if (start.starts_with("ICY ")) {   // a Shoutcast v1 answer passed on by the proxy: as it is
                        rewrite = false;
                        break;
                    }
                    if (proxyAnswers && !std::string_view("HTTP/").starts_with(start) && !std::string_view("ICY ").starts_with(start))
                        return notAProxy("not an HTTP answer");
                    const size_t len = head::length(pending);
                    if (!len) {
                        if (pending.size() <= head::kMaxHead) break;
                        if (proxyAnswers) return notAProxy("an answer head over 32 KB");
                        rewrite = false;   // not HTTP as we know it: pass it on
                        break;
                    }
                    const auto h = head::parseResponse(std::string_view(pending).substr(0, len));
                    if (!h) {
                        if (proxyAnswers) return notAProxy("a malformed answer");
                        rewrite = false;
                        break;
                    }
                    if (h->status == 407 && c.mode == Mode::Http)
                        reportProblem(c.user.empty() ? Report{Problem::AuthRequired, "HTTP proxy " + where(c.host, c.port) + ": wants a user name and password (407)"}
                                                     : Report{Problem::AuthFailed, "HTTP proxy " + where(c.host, c.port) + ": user name or password refused (407)"});
                    else if (c.mode == Mode::Http)
                        reportSuccess();
                    const bool interim = h->status >= 100 && h->status < 200 && h->status != 101;
                    const std::string out = interim ? pending.substr(0, len) : head::forwardResponse(*h);
                    if (!sendAll(client, out.data(), out.size(), d)) return;
                    pending.erase(0, len);
                    if (!interim) rewrite = false;
                }
                if (!rewrite && !pending.empty()) {
                    if (!sendAll(client, pending.data(), pending.size(), d)) return;
                    pending.clear();
                }
            }
        }
    }

    std::once_flag started_;
    SOCKET listener_ = INVALID_SOCKET;
    uint16_t port_ = 0;
};

} // namespace

const char* modeName(Mode m) {
    switch (m) {
    case Mode::Off: return "off";
    case Mode::Http: return "http";
    case Mode::Socks5: return "socks5";
    default: return "system";
    }
}

std::optional<Mode> parseMode(std::string_view s) {
    if (s == "system") return Mode::System;
    if (s == "off") return Mode::Off;
    if (s == "http") return Mode::Http;
    if (s == "socks5") return Mode::Socks5;
    return std::nullopt;
}

bool proxyDown(Problem p) { return p != Problem::None && p != Problem::Refused; }

void configure(Config config) {
    {
        auto& s = state();
        std::lock_guard lock(s.m);
        if (s.config == config) return;
        s.config = std::move(config);
        s.last = {};
        g_mode.store(static_cast<int>(s.config.mode));
        g_generation.fetch_add(1);   // the bridge's tunnels of the old setting end (relay())
        if (s.config.named())
            ST_LOG_INFO(kTag, "{} proxy {}{}{}", s.config.mode == Mode::Http ? "HTTP" : "SOCKS5",
                        s.config.usable() ? where(s.config.host, s.config.port) : std::string("(no address)"),
                        s.config.user.empty() ? "" : " with a user name", s.config.bypassLocal ? ", local addresses direct" : "");
        else
            ST_LOG_INFO(kTag, "{}", s.config.mode == Mode::Off ? "no proxy (direct)" : "the system proxy");
    }
    if (named()) Bridge::get().port();   // listening before the first request needs it
}

Config current() {
    auto& s = state();
    std::lock_guard lock(s.m);
    return s.config;
}

Mode mode() { return static_cast<Mode>(g_mode.load()); }
bool named() { return mode() == Mode::Http || mode() == Mode::Socks5; }
uint64_t generation() { return g_generation.load(); }

SessionKind sessionKind() {
    switch (mode()) {
    case Mode::System: return SessionKind::Automatic;
    case Mode::Off: return SessionKind::None;
    default: return SessionKind::Bridge;
    }
}

std::wstring bridgeProxyName() {
    const uint16_t p = Bridge::get().port();
    return p ? std::format(L"127.0.0.1:{}", p) : std::wstring(kUnavailable);
}

void* openSession(const wchar_t* agent, unsigned long flags, SessionKind kind) {
    switch (kind) {
    case SessionKind::None: return WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, flags);
    case SessionKind::Bridge: {
        const std::wstring name = bridgeProxyName();
        // No bypass list: the bridge decides (WinHTTP would otherwise go direct for "<local>" names).
        return WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_NAMED_PROXY, name.c_str(), WINHTTP_NO_PROXY_BYPASS, flags);
    }
    default: {
        HINTERNET h = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, flags);
        if (!h)   // WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY needs Windows 8.1+
            h = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, flags);
        return h;
    }
    }
}

SessionSet::SessionSet(std::wstring agent, unsigned long flags, std::function<void(void*)> setup)
    : agent_(std::move(agent)), flags_(flags), setup_(std::move(setup)) {}

void* SessionSet::get() {
    const SessionKind kind = sessionKind();
    std::lock_guard lock(m_);
    void*& s = sessions_[static_cast<int>(kind)];
    if (!s) {
        s = openSession(agent_.c_str(), flags_, kind);
        if (s && setup_) setup_(s);
    }
    return s;
}

uintptr_t openConnection(const std::string& host, uint16_t port, int timeoutMs, void* cancelEvent, std::string& error) {
    const Config c = current();
    const Deadline d{Clock::now() + std::chrono::milliseconds(timeoutMs), static_cast<HANDLE>(cancelEvent)};
    Report why;
    std::string early;   // an HTTP proxy's bytes after its CONNECT answer: none in practice
    Sock s = openTunnel(c, Target{host, port}, d, why, early);
    if (!s) {
        if (c.named()) reportProblem(why);
        error = why.detail.empty() ? "cannot connect" : why.detail;
        return INVALID_SOCKET;
    }
    if (c.named()) reportSuccess();
    if (!early.empty()) {
        error = "unexpected data from the proxy";
        return INVALID_SOCKET;
    }
    return s.release();
}

std::wstring browserArguments() {
    switch (mode()) {
    case Mode::System: return {};
    case Mode::Off: return L"--no-proxy-server";
    default:
        // Everything to the bridge; no name resolution of its own (the bridge or the proxy resolves), no DNS over
        // HTTPS (Chromium sends its probes and queries past any proxy), no WebRTC UDP outside the proxy.
        return L"--proxy-server=http://" + bridgeProxyName() +
               L" \"--host-resolver-rules=MAP * ~NOTFOUND , EXCLUDE 127.0.0.1\" --disable-features=DnsOverHttps"
               L" --force-webrtc-ip-handling-policy=disable_non_proxied_udp";
    }
}

void setListener(std::function<void(const Report&)> listener) {
    auto& s = state();
    std::lock_guard lock(s.m);
    s.listener = std::move(listener);
}

Report lastProblem() {
    auto& s = state();
    std::lock_guard lock(s.m);
    return s.last;
}

uint16_t bridgePort() { return Bridge::get().port(); }

TestResult test(int timeoutMs) {
    const auto t0 = Clock::now();
    const Config c = current();
    TestResult out;
    auto elapsed = [&] { return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count()); };
    if (c.named()) {
        const Deadline d{t0 + std::chrono::milliseconds(timeoutMs)};
        std::string early;
        Sock s = openTunnel(c, Target{"www.youtube.com", 443}, d, out.report, early);
        if (!s) {
            if (out.report.problem == Problem::None) out.report = {Problem::Unreachable, "cannot connect"};
            out.ms = elapsed();
            ST_LOG_INFO(kTag, "test: {}", out.report.detail);
            return out;
        }
    }
    try {
        const auto r = http::get("https://www.youtube.com/generate_204");
        out.status = r.statusCode;
        out.ok = r.statusCode >= 200 && r.statusCode < 300;
        if (!out.ok) out.report = {Problem::Refused, std::format("HTTP {}", r.statusCode)};
    } catch (const std::exception& e) {
        out.report = {Problem::Refused, e.what()};
        // A failure the bridge saw meanwhile says more than WinHTTP's error number.
        if (const Report last = lastProblem(); c.named() && last.problem != Problem::None) out.report = last;
    }
    out.ms = elapsed();
    ST_LOG_INFO(kTag, "test ({}): {} in {} ms{}", modeName(c.mode), out.ok ? "ok" : "failed", out.ms,
                out.ok ? std::string() : ": " + out.report.detail);
    return out;
}

} // namespace st::proxy
