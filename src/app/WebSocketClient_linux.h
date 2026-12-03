#pragma once
// Linux: a WebSocket client (RFC 6455) for listen together's MQTT (app/JamMqtt; WinHTTP's WebSocket on Windows):
// ws:// and wss:// through the app-wide proxy (core/Proxy openConnection: CONNECT / SOCKS5, or direct), TLS with the
// system's trust store and the host name checked (app/NetStream_linux), one subprotocol, binary messages.
//
// Thread use: one thread receives while another sends; abort() from any thread ends a blocked connect() / receive().
// Standalone: core/Proxy, OpenSSL, POSIX.
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace st::app::net {

class Stream;

class WebSocketClient {
public:
    WebSocketClient();
    ~WebSocketClient();
    WebSocketClient(const WebSocketClient&) = delete;
    WebSocketClient& operator=(const WebSocketClient&) = delete;

    // TCP (proxy setting) + TLS (secure) + the HTTP upgrade (101, Sec-WebSocket-Accept checked) within `timeoutMs`.
    // `protocol` goes out as Sec-WebSocket-Protocol. False with `error` set.
    bool connect(const std::string& host, uint16_t port, bool secure, const std::string& path, const std::string& protocol,
                 int timeoutMs, std::string& error);

    // One binary message (masked, as a client must). False when the connection is gone.
    bool sendBinary(std::span<const uint8_t> data);

    enum class Result { Data, Timeout, Closed, Error };
    // Waits up to `timeoutMs` for message bytes: Data appends the payload of data frames (text, binary, continuation;
    // message boundaries are not kept: MQTT is a byte stream) to `out`. Pings are answered here. Closed = the server's
    // close frame or the end of the connection; Error with `why`.
    Result receive(std::vector<uint8_t>& out, int timeoutMs, std::string& why);

    // The orderly end: a close frame (1000), then the server's answer is up to receive().
    void close();
    // Any thread: cuts the connection (or the connect in progress).
    void abort();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace st::app::net
