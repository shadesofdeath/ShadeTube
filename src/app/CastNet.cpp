#include "app/CastNet.h"

#include "app/CastProtocol.h"
#include "core/Http.h"
#include "core/Proxy.h"

#ifdef _WIN32
#define SECURITY_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#include <schannel.h>
#include <security.h>
#include <sspi.h>
#else
// Linux: POSIX sockets under the Winsock names, getifaddrs(), OpenSSL (randomness; TLS through app/NetStream_linux).
#include "app/NetStream_linux.h"
#include "app/SocketCompat_linux.h"

#include <ifaddrs.h>
#include <net/if.h>
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
#include <Security/SecRandom.h>
#else
#include <openssl/rand.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>

namespace st::app::cast {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

SOCKET sock(uintptr_t s) { return static_cast<SOCKET>(s); }

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Waits until `s` is readable (or has an error / EOF). 1 = ready, 0 = timeout, -1 = error.
int waitReadable(SOCKET s, int timeoutMs) {
    WSAPOLLFD fd{s, POLLRDNORM, 0};
    const int n = WSAPoll(&fd, 1, std::max(0, timeoutMs));
    if (n == SOCKET_ERROR) return -1;
    if (n == 0) return 0;
    return 1;
}

bool sendAll(SOCKET s, const char* data, size_t size) {
#ifdef _WIN32
    constexpr int kFlags = 0;
#else
    constexpr int kFlags = MSG_NOSIGNAL;   // a device that hung up must not raise SIGPIPE
#endif
    while (size > 0) {
        const int n = static_cast<int>(::send(s, data, static_cast<int>(std::min<size_t>(size, 1 << 20)), kFlags));
        if (n <= 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

} // namespace

#ifdef _WIN32
WinsockScope::WinsockScope() {
    WSADATA wsa{};
    ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}

WinsockScope::~WinsockScope() {
    if (ok) WSACleanup();
}
#else
WinsockScope::WinsockScope() { ok = true; }   // nothing to start on Linux
WinsockScope::~WinsockScope() = default;
#endif

uintptr_t tcpConnect(const std::string& host, uint16_t port, int timeoutMs, std::string* error) {
    auto fail = [&](std::string why) {
        if (error) *error = std::move(why);
        return ~uintptr_t(0);
    };
    // Casting is LAN traffic and never goes through the app-wide proxy (core/Proxy). While one is set, only local
    // targets are reached (an address from the network's answers could name any host): nothing goes past the proxy.
    if (proxy::named() && !http::isLocalHost(host, false) && !proxy::isLocalName(host))
        return fail(host + " is not on the local network (a proxy is set)");
#ifndef _WIN32
    std::string why;
    const int fd = net::tcpConnect(host, port, timeoutMs, why, true);   // IPv4, as on Windows
    if (fd < 0) return fail(why);
    int noDelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof noDelay);
    return static_cast<uintptr_t>(fd);
#else
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res)
        return fail("cannot resolve " + host);
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        return fail("socket() failed");
    }
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    const int rc = ::connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return fail("connect failed: " + std::to_string(WSAGetLastError()));
    }
    WSAPOLLFD fd{s, POLLWRNORM, 0};
    const int n = WSAPoll(&fd, 1, timeoutMs);
    int soErr = 0;
    int len = sizeof soErr;
    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
    if (n <= 0 || (fd.revents & (POLLERR | POLLHUP)) || soErr != 0) {
        closesocket(s);
        return fail(n == 0 ? "connect timed out" : "connect refused (" + std::to_string(soErr) + ")");
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
    return static_cast<uintptr_t>(s);
#endif
}

void closeSocket(uintptr_t s) {
    if (s != ~uintptr_t(0)) closesocket(sock(s));
}

std::string localAddressFor(const std::string& ip) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return {};
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    std::string out;
    if (inet_pton(AF_INET, ip.c_str(), &to.sin_addr) == 1 && ::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0) {
        sockaddr_in me{};
#ifdef _WIN32
        int len = sizeof me;
#else
        socklen_t len = sizeof me;
#endif
        if (getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0) {
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &me.sin_addr, buf, sizeof buf)) out = buf;
        }
    }
    closesocket(s);
    if (out == "0.0.0.0") out.clear();
    return out;
}

#ifdef _WIN32
std::vector<std::string> interfaceAddresses() {
    std::vector<std::string> out;
    std::vector<unsigned char> buf;
    ULONG size = 16 * 1024;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                  reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (a->Flags & IP_ADAPTER_NO_MULTICAST) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            char ip[INET_ADDRSTRLEN] = {};
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof ip)) continue;
            const std::string s = ip;
            if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0 || s == "0.0.0.0") continue;
            if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
        }
    }
    return out;
}

#else
std::vector<std::string> interfaceAddresses() {
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if (!(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK) || !(a->ifa_flags & IFF_MULTICAST)) continue;
        char ip[INET_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(a->ifa_addr)->sin_addr, ip, sizeof ip)) continue;
        const std::string s = ip;
        if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0 || s == "0.0.0.0") continue;
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    }
    freeifaddrs(list);
    return out;
}
#endif

std::string randomToken() {
    uint8_t b[16] = {};
#ifdef _WIN32
    BCryptGenRandom(nullptr, b, sizeof b, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
#elif defined(__APPLE__) && defined(ST_NATIVE_MAC)
    (void)SecRandomCopyBytes(kSecRandomDefault, sizeof b, b);
#else
    RAND_bytes(b, sizeof b);
#endif
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (uint8_t v : b) {
        out += hex[v >> 4];
        out += hex[v & 15];
    }
    return out;
}

// ---- HTTP ------------------------------------------------------------------------------------------------------------

std::string HttpResult::header(std::string_view name) const {
    for (const auto& [k, v] : headers)
        if (k == name) return v;
    return {};
}

HttpResult httpRequest(const std::string& method, const std::string& url,
                       const std::vector<std::pair<std::string, std::string>>& headers, const std::string& body, int timeoutMs,
                       size_t maxBody) {
    HttpResult r;
    std::string host, path;
    uint16_t port = 0;
    if (!splitHttpUrl(url, host, port, path)) {
        r.error = "not an http URL";
        return r;
    }
    const int64_t deadline = nowMs() + std::max(1000, timeoutMs) * 2;
    const uintptr_t raw = tcpConnect(host, port, timeoutMs, &r.error);
    if (raw == ~uintptr_t(0)) return r;
    SOCKET s = sock(raw);
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: " + host + (port != 80 ? ":" + std::to_string(port) : "") +
                      "\r\nConnection: close\r\n";
    for (const auto& [k, v] : headers) req += k + ": " + v + "\r\n";
    if (!body.empty() || method == "POST") req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n";
    req += body;
    if (!sendAll(s, req.data(), req.size())) {
        closesocket(s);
        r.error = "send failed";
        return r;
    }
    std::string in;
    bool eof = false;
    auto readMore = [&]() -> bool {
        const int64_t left = deadline - nowMs();
        if (left <= 0) return false;
        if (waitReadable(s, static_cast<int>(left)) <= 0) return false;
        char buf[16384];
        const int n = ::recv(s, buf, sizeof buf, 0);
        if (n <= 0) {
            eof = true;
            return false;
        }
        in.append(buf, static_cast<size_t>(n));
        return true;
    };
    size_t headEnd;
    while ((headEnd = in.find("\r\n\r\n")) == std::string::npos) {
        if (in.size() > 64 * 1024 || !readMore()) {
            closesocket(s);
            r.error = eof ? "connection closed" : "no answer";
            return r;
        }
    }
    // Status line + headers.
    {
        const std::string head = in.substr(0, headEnd);
        size_t pos = head.find("\r\n");
        const std::string status = head.substr(0, pos);
        const size_t sp = status.find(' ');
        r.status = sp == std::string::npos ? 0 : std::atoi(status.c_str() + sp + 1);
        while (pos != std::string::npos && pos < head.size()) {
            const size_t start = pos + 2;
            size_t e = head.find("\r\n", start);
            const std::string line = head.substr(start, e == std::string::npos ? std::string::npos : e - start);
            pos = e;
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string v = line.substr(colon + 1);
            v.erase(0, v.find_first_not_of(" \t"));
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
            r.headers.emplace_back(lower(line.substr(0, colon)), v);
        }
    }
    in.erase(0, headEnd + 4);
    const bool chunked = lower(r.header("transfer-encoding")).find("chunked") != std::string::npos;
    const std::string cl = r.header("content-length");
    if (method == "HEAD" || r.status == 204 || r.status == 304) {
        closesocket(s);
        return r;
    }
    if (chunked) {
        std::string out;
        size_t p = 0;
        for (;;) {
            size_t eol;
            while ((eol = in.find("\r\n", p)) == std::string::npos)
                if (!readMore()) goto done;
            const size_t size = std::strtoul(in.c_str() + p, nullptr, 16);
            p = eol + 2;
            if (size == 0) break;
            while (in.size() < p + size + 2)
                if (!readMore()) goto done;
            out.append(in, p, size);
            p += size + 2;
            if (out.size() > maxBody) break;
        }
    done:
        r.body = std::move(out);
    } else if (!cl.empty()) {
        const size_t want = std::min<size_t>(std::strtoull(cl.c_str(), nullptr, 10), maxBody);
        while (in.size() < want && readMore()) {
        }
        r.body = in.substr(0, std::min(want, in.size()));
    } else {
        while (in.size() < maxBody && readMore()) {
        }
        r.body = in.substr(0, std::min(maxBody, in.size()));
    }
    closesocket(s);
    return r;
}

// ---- TLS (Schannel) --------------------------------------------------------------------------------------------------
#ifdef _WIN32

struct TlsClient::Impl {
    SOCKET s = INVALID_SOCKET;
    CredHandle cred{};
    bool haveCred = false;
    CtxtHandle ctx{};
    bool haveCtx = false;
    SecPkgContext_StreamSizes sizes{};
    std::string in;      // received, not yet decrypted
    std::string plain;   // decrypted, not yet handed out
    std::atomic<bool> closed{false};
    std::atomic<bool> ready{false};

    ~Impl() {
        if (haveCtx) DeleteSecurityContext(&ctx);
        if (haveCred) FreeCredentialsHandle(&cred);
        if (s != INVALID_SOCKET) closesocket(s);
    }

    // Receives into `in` within the deadline. False on timeout / close.
    bool fill(int64_t deadline) {
        const int64_t left = deadline - nowMs();
        if (left <= 0 || closed) return false;
        if (waitReadable(s, static_cast<int>(left)) <= 0) return false;
        char buf[16384];
        const int n = ::recv(s, buf, sizeof buf, 0);
        if (n <= 0) return false;
        in.append(buf, static_cast<size_t>(n));
        return true;
    }

    bool handshake(int timeoutMs, std::string& error) {
        SCHANNEL_CRED sc{};
        sc.dwVersion = SCHANNEL_CRED_VERSION;
        sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
        sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_NO_SERVERNAME_CHECK;
        SECURITY_STATUS st = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                                       nullptr, &sc, nullptr, nullptr, &cred, nullptr);
        if (st != SEC_E_OK) {
            error = "AcquireCredentialsHandle failed: " + std::to_string(st);
            return false;
        }
        haveCred = true;
        const ULONG flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_EXTENDED_ERROR |
                            ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION;
        ULONG attrs = 0;
        const int64_t deadline = nowMs() + timeoutMs;
        {
            SecBuffer outB{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc outD{SECBUFFER_VERSION, 1, &outB};
            st = InitializeSecurityContextW(&cred, nullptr, nullptr, flags, 0, 0, nullptr, 0, &ctx, &outD, &attrs, nullptr);
            if (st != SEC_I_CONTINUE_NEEDED) {
                error = "TLS start failed: " + std::to_string(st);
                return false;
            }
            haveCtx = true;
            const bool sent = outB.pvBuffer && sendAll(s, static_cast<const char*>(outB.pvBuffer), outB.cbBuffer);
            if (outB.pvBuffer) FreeContextBuffer(outB.pvBuffer);
            if (!sent) {
                error = "TLS hello not sent";
                return false;
            }
        }
        bool needData = true;
        for (;;) {
            if (needData && !fill(deadline)) {
                error = "TLS handshake: no answer";
                return false;
            }
            SecBuffer inB[2] = {{static_cast<ULONG>(in.size()), SECBUFFER_TOKEN, in.data()}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc inD{SECBUFFER_VERSION, 2, inB};
            SecBuffer outB{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc outD{SECBUFFER_VERSION, 1, &outB};
            st = InitializeSecurityContextW(&cred, &ctx, nullptr, flags, 0, 0, &inD, 0, nullptr, &outD, &attrs, nullptr);
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                needData = true;
                continue;
            }
            if (outB.pvBuffer) {
                const bool sent = outB.cbBuffer == 0 || sendAll(s, static_cast<const char*>(outB.pvBuffer), outB.cbBuffer);
                FreeContextBuffer(outB.pvBuffer);
                if (!sent) {
                    error = "TLS handshake: send failed";
                    return false;
                }
            }
            if (inB[1].BufferType == SECBUFFER_EXTRA && inB[1].cbBuffer > 0) in.erase(0, in.size() - inB[1].cbBuffer);
            else in.clear();
            if (st == SEC_E_OK) break;
            if (st == SEC_I_CONTINUE_NEEDED || st == SEC_I_INCOMPLETE_CREDENTIALS) {
                needData = in.empty();
                continue;
            }
            error = "TLS handshake failed: " + std::to_string(st);
            return false;
        }
        if (QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes) != SEC_E_OK) {
            error = "TLS: no stream sizes";
            return false;
        }
        return true;
    }
};

TlsClient::TlsClient() : impl_(std::make_unique<Impl>()) {}
TlsClient::~TlsClient() = default;

bool TlsClient::connect(const std::string& host, uint16_t port, int timeoutMs, std::string* error) {
    std::string err;
    const uintptr_t s = tcpConnect(host, port, timeoutMs, &err);
    if (s == ~uintptr_t(0)) {
        if (error) *error = err;
        return false;
    }
    impl_->s = sock(s);
    if (!impl_->handshake(timeoutMs, err)) {
        if (error) *error = err;
        return false;
    }
    impl_->ready = true;
    return true;
}

bool TlsClient::open() const { return impl_->ready && !impl_->closed; }

bool TlsClient::send(std::string_view data) {
    if (!open()) return false;
    auto& im = *impl_;
    while (!data.empty()) {
        const size_t n = std::min<size_t>(data.size(), im.sizes.cbMaximumMessage);
        std::string buf(im.sizes.cbHeader + n + im.sizes.cbTrailer, '\0');
        std::memcpy(buf.data() + im.sizes.cbHeader, data.data(), n);
        SecBuffer b[4] = {{im.sizes.cbHeader, SECBUFFER_STREAM_HEADER, buf.data()},
                          {static_cast<ULONG>(n), SECBUFFER_DATA, buf.data() + im.sizes.cbHeader},
                          {im.sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, buf.data() + im.sizes.cbHeader + n},
                          {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc d{SECBUFFER_VERSION, 4, b};
        if (EncryptMessage(&im.ctx, 0, &d, 0) != SEC_E_OK) return false;
        if (!sendAll(im.s, buf.data(), b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer)) {
            im.closed = true;
            return false;
        }
        data.remove_prefix(n);
    }
    return true;
}

int TlsClient::recv(std::string& out, int timeoutMs) {
    auto& im = *impl_;
    if (!im.plain.empty()) {
        const int n = static_cast<int>(im.plain.size());
        out += im.plain;
        im.plain.clear();
        return n;
    }
    if (!open()) return -1;
    const int64_t deadline = nowMs() + timeoutMs;
    bool needData = im.in.empty();
    for (;;) {
        if (needData) {
            if (im.closed) return -1;
            const int64_t left = deadline - nowMs();
            if (left < 0) return 0;
            const int w = waitReadable(im.s, static_cast<int>(left));
            if (w == 0) return 0;
            if (w < 0) return -1;
            char buf[16384];
            const int n = ::recv(im.s, buf, sizeof buf, 0);
            if (n <= 0) {
                im.closed = true;
                return -1;
            }
            im.in.append(buf, static_cast<size_t>(n));
        }
        SecBuffer b[4] = {{static_cast<ULONG>(im.in.size()), SECBUFFER_DATA, im.in.data()},
                          {0, SECBUFFER_EMPTY, nullptr},
                          {0, SECBUFFER_EMPTY, nullptr},
                          {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc d{SECBUFFER_VERSION, 4, b};
        const SECURITY_STATUS st = DecryptMessage(&im.ctx, &d, 0, nullptr);
        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            needData = true;
            continue;
        }
        if (st == SEC_I_CONTEXT_EXPIRED) {   // close_notify
            im.closed = true;
            return -1;
        }
        if (st != SEC_E_OK) {   // includes SEC_I_RENEGOTIATE: not offered (TLS 1.2 only, no renegotiation)
            im.closed = true;
            return -1;
        }
        std::string plain, extra;
        for (const auto& sb : b) {
            if (sb.BufferType == SECBUFFER_DATA && sb.cbBuffer) plain.append(static_cast<const char*>(sb.pvBuffer), sb.cbBuffer);
            if (sb.BufferType == SECBUFFER_EXTRA && sb.cbBuffer) extra.assign(im.in.data() + im.in.size() - sb.cbBuffer, sb.cbBuffer);
        }
        im.in = std::move(extra);
        if (!plain.empty()) {
            out += plain;
            return static_cast<int>(plain.size());
        }
        needData = im.in.empty();
    }
}

void TlsClient::close() {
    auto& im = *impl_;
    if (im.closed.exchange(true)) return;
    if (im.s != INVALID_SOCKET) shutdown(im.s, SD_BOTH);
}

void TlsClient::finish(int ms) {
    auto& im = *impl_;
    if (!im.closed && im.s != INVALID_SOCKET) {
        shutdown(im.s, SD_SEND);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        std::string drop;
        while (std::chrono::steady_clock::now() < until) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
            if (recv(drop, static_cast<int>(std::clamp<long long>(left, 1, 100))) < 0) break;
            drop.clear();
        }
    }
    close();
}
#else
// ---- TLS (OpenSSL, app/NetStream_linux) -------------------------------------------------------------------------------
// The same contract as Schannel's: TLS 1.2+, the device's certificate not checked (no name it could prove).

struct TlsClient::Impl {
    std::unique_ptr<net::Stream> stream;
    std::atomic<bool> ready{false};
};

TlsClient::TlsClient() : impl_(std::make_unique<Impl>()) {}
TlsClient::~TlsClient() = default;

bool TlsClient::connect(const std::string& host, uint16_t port, int timeoutMs, std::string* error) {
    std::string err;
    const uintptr_t s = tcpConnect(host, port, timeoutMs, &err);
    if (s == ~uintptr_t(0)) {
        if (error) *error = err;
        return false;
    }
    impl_->stream = std::make_unique<net::Stream>(static_cast<int>(s));
    if (!impl_->stream->startTls(host, false, timeoutMs, err)) {
        if (error) *error = err;
        return false;
    }
    impl_->ready = true;
    return true;
}

bool TlsClient::open() const { return impl_->ready && impl_->stream && !impl_->stream->closed(); }

bool TlsClient::send(std::string_view data) { return open() && impl_->stream->writeAll(data.data(), data.size()); }

int TlsClient::recv(std::string& out, int timeoutMs) {
    if (!open()) return -1;
    char buf[16384];
    const int n = impl_->stream->read(buf, sizeof buf, std::max(0, timeoutMs));
    if (n > 0) out.append(buf, static_cast<size_t>(n));
    return n;
}

void TlsClient::close() {
    if (impl_->stream) impl_->stream->shutdown();
}

void TlsClient::finish(int ms) {
    if (open()) {
        impl_->stream->shutdownWrite();
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        std::string drop;
        while (std::chrono::steady_clock::now() < until) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
            if (recv(drop, static_cast<int>(std::clamp<long long>(left, 1, 100))) < 0) break;
            drop.clear();
        }
    }
    close();
}
#endif

} // namespace st::app::cast
