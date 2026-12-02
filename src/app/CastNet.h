#pragma once
// Casting (app/Casting), the blocking network pieces its threads use: Winsock start-up, a TCP connect with a timeout,
// a minimal HTTP/1.1 client for the UPnP devices on the LAN (no proxy, no TLS, Connection: close, Content-Length /
// chunked / until close bodies with a size cap), the local address that reaches a device, random tokens, and a TLS
// client over Schannel for CASTV2 (TLS 1.2; the device's self-signed certificate is not checked, as every Cast sender
// does: the device has no name a certificate could prove).
//
// Standalone (no app headers): cast_test compiles it directly. Thread-safe as far as each object is used by one thread
// at a time (close() may come from another thread).
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace st::app::cast {

// WSAStartup / WSACleanup for the scope's lifetime.
struct WinsockScope {
    WinsockScope();
    ~WinsockScope();
    WinsockScope(const WinsockScope&) = delete;
    WinsockScope& operator=(const WinsockScope&) = delete;
    bool ok = false;
};

// A connected TCP socket (blocking), or ~0 with `error` set.
uintptr_t tcpConnect(const std::string& host, uint16_t port, int timeoutMs, std::string* error = nullptr);
void closeSocket(uintptr_t s);
// The IPv4 of this PC's interface that routes to `ip` ("" when none: no route, a bad address).
std::string localAddressFor(const std::string& ip);
// IPv4 addresses of the adapters that are up (no loopback, no link-local 169.254.x).
std::vector<std::string> interfaceAddresses();
// 32 lower-case hex digits of system randomness (BCryptGenRandom).
std::string randomToken();

struct HttpResult {
    int status = 0;                 // 0 = no answer (`error` says why)
    std::vector<std::pair<std::string, std::string>> headers;   // names lower-cased
    std::string body;
    std::string error;
    std::string header(std::string_view lowerName) const;
};
// One request to an http:// URL: Host, Connection: close, Content-Length (with a body) added; `headers` as given.
HttpResult httpRequest(const std::string& method, const std::string& url,
                       const std::vector<std::pair<std::string, std::string>>& headers = {}, const std::string& body = {},
                       int timeoutMs = 4000, size_t maxBody = 1u << 20);

// TLS client (Schannel).
class TlsClient {
public:
    TlsClient();
    ~TlsClient();
    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;

    // Connects and completes the handshake. False with `error` set.
    bool connect(const std::string& host, uint16_t port, int timeoutMs, std::string* error = nullptr);
    // Sends all of it (encrypted). False when the connection is gone.
    bool send(std::string_view data);
    // Waits up to `timeoutMs` for decrypted bytes: > 0 bytes appended to `out`, 0 = nothing yet, -1 = closed / error.
    int recv(std::string& out, int timeoutMs);
    // Any thread: shuts the socket (a blocked recv() returns -1).
    void close();
    // The orderly end (the worker thread): no more sending, then what the peer still sends is read and dropped until it
    // closes too (at most `ms`), then close(). What was sent last arrives (an abrupt close can reset it away).
    void finish(int ms);
    bool open() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace st::app::cast
