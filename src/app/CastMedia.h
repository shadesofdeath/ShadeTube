#pragma once
// Casting (app/Casting), the media server: a cast device fetches what it plays from this PC over HTTP, so while casting
// a small server listens on the LAN address that reaches the device. Each published item gets a path under a random
// per-run token (`/<token>/<n>.<ext>`): nothing else is served, a guessed path is a 404. GET and HEAD, byte ranges
// (one range: "a-b", "a-", "-n"), keep-alive, and the DLNA headers renderers look for (transferMode / contentFeatures).
//
// Reads block (a stream still downloading, a decoder), so every connection has its own thread (at most 24 at once);
// stop() cancels the items, shuts the sockets and joins everything. Standalone (no app headers): cast_test serves
// from it on 127.0.0.1.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace st::app::cast {

// Something to serve. length() and read() may block; cancel() (any thread) makes them fail.
class Resource {
public:
    virtual ~Resource() = default;
    virtual int64_t length() = 0;                                       // -1 = unavailable
    virtual int64_t read(int64_t offset, uint8_t* dst, size_t size) = 0;   // > 0 bytes, 0 = end, -1 = failed
    virtual std::string contentType() = 0;                              // after length()
    virtual bool transcoded() const { return false; }
    virtual void cancel() {}
};

// Bytes in memory (a cover picture).
class BytesResource : public Resource {
public:
    BytesResource(std::string bytes, std::string type) : bytes_(std::move(bytes)), type_(std::move(type)) {}
    int64_t length() override { return static_cast<int64_t>(bytes_.size()); }
    int64_t read(int64_t offset, uint8_t* dst, size_t size) override;
    std::string contentType() override { return type_; }

private:
    std::string bytes_, type_;
};

// A Range header ("bytes=a-b", "a-", "-n"; the first range only) within `total` bytes -> [first, last]. False = not
// satisfiable (416); `has` = a range was asked for (otherwise the whole thing).
bool parseRange(const std::string& header, int64_t total, int64_t& first, int64_t& last, bool& has);

class MediaServer {
public:
    struct Request {   // what the log hook sees
        std::string peer, method, path, range;
        int status = 0;
        int64_t bytes = 0;   // body bytes sent
    };

    MediaServer();
    ~MediaServer();
    MediaServer(const MediaServer&) = delete;
    MediaServer& operator=(const MediaServer&) = delete;

    // Listens on `bindIp` (an ephemeral port, or `port`). False with `error` set. `advertiseIp` is the host the URLs
    // carry ("" = bindIp; a server bound to 0.0.0.0 needs one).
    bool start(const std::string& bindIp, uint16_t port = 0, const std::string& advertiseIp = {}, std::string* error = nullptr);
    void stop();
    bool running() const { return running_.load(); }
    uint16_t port() const { return port_; }
    std::string host() const { return host_; }

    // The URL a device fetches `r` at ("http://192.168.1.20:51234/<token>/7.m4a").
    std::string publish(std::shared_ptr<Resource> r, const std::string& ext);
    // The item at a path ("/<token>/<n>.<ext>", as in its URL); null = none. The phone remote serves the web player's
    // items from it (its /media/... route) instead of this server's own socket.
    std::shared_ptr<Resource> resource(const std::string& path) const { return find(path); }
    // Cancels and forgets an item (its open connections end).
    void unpublish(const std::string& url);
    // Forgets every item except the URLs given.
    void retainOnly(const std::vector<std::string>& urls);
    size_t published() const;
    int activeConnections() const { return connections_.load(); }
    // Connections accepted since start() (any peer): 0 after a device failed to load = it never reached this PC.
    uint64_t acceptedConnections() const { return accepted_.load(); }

    // Every answered request (on a connection thread). Set before start().
    std::function<void(const Request&)> onRequest;

private:
    struct Conn;
    void acceptLoop();
    void serve(std::shared_ptr<Conn> c);
    std::shared_ptr<Resource> find(const std::string& path) const;

    std::atomic<bool> running_{false};
    uintptr_t listener_ = ~uintptr_t(0);
    uint16_t port_ = 0;
    std::string host_;
    std::string token_;
    std::thread acceptThread_;
    mutable std::mutex mu_;
    std::map<std::string, std::shared_ptr<Resource>> items_;   // path -> item
    uint64_t nextId_ = 1;
    std::vector<std::shared_ptr<Conn>> conns_;
    std::atomic<int> connections_{0};
    std::atomic<uint64_t> accepted_{0};
    bool wsa_ = false;
};

} // namespace st::app::cast
