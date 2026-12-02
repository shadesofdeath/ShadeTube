#pragma once
// Linux: a connected TCP socket, optionally TLS (OpenSSL), for the code that speaks a protocol itself over a stream
// (app/WebSocketClient: listen together's MQTT over WebSocket; app/CastNet: CASTV2). What WinHTTP's WebSocket and
// Schannel do on Windows.
//
// One reader thread and one writer thread may use a Stream at the same time (the TLS state is locked around each
// OpenSSL call; the socket is non-blocking and waits in poll() unlocked); shutdown() works from any thread and makes a
// blocked read() / write() return. Standalone: OpenSSL and POSIX only.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace st::app::net {

class Stream {
public:
    // Takes over a connected socket (blocking or not): it is made non-blocking, close-on-exec, TCP_NODELAY.
    explicit Stream(int fd);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // TLS 1.2+ client handshake within `timeoutMs`. verify: the server's certificate must chain to the system's trust
    // store and name `host` (a DNS name or an IP literal; the name also goes out as SNI). Without verify (a Cast device:
    // self-signed, no name to prove) anything is accepted. False with `error` set.
    bool startTls(const std::string& host, bool verify, int timeoutMs, std::string& error);
    bool tls() const;

    // Sends all of it within `timeoutMs` (< 0: no limit). False when the connection is gone, shut down or too slow.
    bool writeAll(const void* data, size_t size, int timeoutMs = 30000);
    // Waits up to `timeoutMs` (< 0: no limit) for bytes: > 0 = that many read into `buf`, 0 = nothing yet,
    // -1 = closed (by the peer or shutdown()) or failed.
    int read(void* buf, size_t size, int timeoutMs);

    void shutdown();        // any thread: both directions; read() / write() return
    void shutdownWrite();   // the orderly end: no more sending (TLS: close_notify first)
    bool closed() const;
    int fd() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A TCP connection with a timeout, directly (no proxy): a connected fd, or -1 with `error` set. IPv4 and IPv6 (the
// addresses in getaddrinfo's order, each with what is left of the timeout).
int tcpConnect(const std::string& host, uint16_t port, int timeoutMs, std::string& error, bool ipv4Only = false);

} // namespace st::app::net
