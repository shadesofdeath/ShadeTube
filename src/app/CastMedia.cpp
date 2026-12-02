#include "app/CastMedia.h"

#include "app/CastNet.h"
#include "app/CastProtocol.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using SockLen = int;
constexpr int kSendFlags = 0;
#else
#include "app/SocketCompat_linux.h"
constexpr int kSendFlags = MSG_NOSIGNAL;   // a device that hung up must not raise SIGPIPE
#endif

#include <algorithm>
#include <cctype>
#include <cstring>

namespace st::app::cast {

namespace {

constexpr int kMaxConnections = 24;
constexpr size_t kChunk = 64 * 1024;

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

bool sendAll(SOCKET s, const char* data, size_t size) {
    while (size > 0) {
        const int n = static_cast<int>(::send(s, data, static_cast<int>(std::min<size_t>(size, 1 << 20)), kSendFlags));
        if (n <= 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

// "bytes=a-b" -> [a, b] within `total`; false = not satisfiable; `has` = a range was asked for.
bool parseRange(const std::string& header, int64_t total, int64_t& first, int64_t& last, bool& has) {
    has = false;
    first = 0;
    last = total - 1;
    const std::string h = lower(trim(header));
    if (h.rfind("bytes=", 0) != 0) return true;   // no / unknown unit: the whole thing
    std::string spec = h.substr(6);
    if (spec.find(',') != std::string::npos) spec = spec.substr(0, spec.find(','));   // the first range only
    const size_t dash = spec.find('-');
    if (dash == std::string::npos) return true;
    const std::string a = trim(spec.substr(0, dash)), b = trim(spec.substr(dash + 1));
    has = true;
    if (a.empty()) {   // suffix: the last n bytes
        const int64_t n = std::strtoll(b.c_str(), nullptr, 10);
        if (n <= 0) return false;
        first = std::max<int64_t>(0, total - n);
        return total > 0;
    }
    first = std::strtoll(a.c_str(), nullptr, 10);
    if (!b.empty()) last = std::min<int64_t>(std::strtoll(b.c_str(), nullptr, 10), total - 1);
    return first >= 0 && first < total && last >= first;
}

std::string peerOf(SOCKET s) {
    sockaddr_in a{};
    SockLen len = sizeof a;
    if (getpeername(s, reinterpret_cast<sockaddr*>(&a), &len) != 0) return {};
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a.sin_addr, buf, sizeof buf);
    return buf;
}

} // namespace

int64_t BytesResource::read(int64_t offset, uint8_t* dst, size_t size) {
    if (offset < 0) return -1;
    if (offset >= static_cast<int64_t>(bytes_.size())) return 0;
    const size_t n = std::min(size, bytes_.size() - static_cast<size_t>(offset));
    std::memcpy(dst, bytes_.data() + offset, n);
    return static_cast<int64_t>(n);
}

struct MediaServer::Conn {
    SOCKET s = INVALID_SOCKET;
    std::thread thread;
    std::atomic<bool> done{false};
};

MediaServer::MediaServer() {
#ifdef _WIN32
    WSADATA wsa{};
    wsa_ = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#endif
}

MediaServer::~MediaServer() {
    stop();
#ifdef _WIN32
    if (wsa_) WSACleanup();
#endif
}

bool MediaServer::start(const std::string& bindIp, uint16_t port, const std::string& advertiseIp, std::string* error) {
    stop();
    auto fail = [&](std::string why) {
        if (error) *error = std::move(why);
        return false;
    };
#ifdef _WIN32
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return fail("socket() failed");
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
#else
    SOCKET s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);   // exclusive by default (no SO_REUSEADDR)
    if (s == INVALID_SOCKET) return fail("socket() failed");
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, bindIp.c_str(), &a.sin_addr) != 1) {
        closesocket(s);
        return fail("bad bind address " + bindIp);
    }
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 16) != 0) {
        const int e = WSAGetLastError();
        closesocket(s);
        return fail("cannot listen on " + bindIp + ": " + std::to_string(e));
    }
    sockaddr_in got{};
    SockLen len = sizeof got;
    getsockname(s, reinterpret_cast<sockaddr*>(&got), &len);
    port_ = ntohs(got.sin_port);
    host_ = advertiseIp.empty() ? bindIp : advertiseIp;
    token_ = randomToken();
    listener_ = static_cast<uintptr_t>(s);
    running_ = true;
    acceptThread_ = std::thread([this] { acceptLoop(); });
    return true;
}

void MediaServer::stop() {
    if (!running_.exchange(false)) {
        if (acceptThread_.joinable()) acceptThread_.join();
        return;
    }
#ifndef _WIN32
    // Linux: closing a socket doesn't end an accept() blocked on it in another thread; shutting it down does.
    if (listener_ != ~uintptr_t(0)) shutdown(static_cast<SOCKET>(listener_), SHUT_RDWR);
#endif
    if (listener_ != ~uintptr_t(0)) closesocket(static_cast<SOCKET>(listener_));
    if (acceptThread_.joinable()) acceptThread_.join();
    listener_ = ~uintptr_t(0);
    std::vector<std::shared_ptr<Conn>> conns;
    {
        std::lock_guard lock(mu_);
        for (auto& [path, r] : items_) r->cancel();
        items_.clear();
        conns.swap(conns_);
        for (auto& c : conns)
            if (c->s != INVALID_SOCKET) shutdown(c->s, SD_BOTH);
    }
    for (auto& c : conns)
        if (c->thread.joinable()) c->thread.join();
}

std::string MediaServer::publish(std::shared_ptr<Resource> r, const std::string& ext) {
    std::lock_guard lock(mu_);
    const std::string path = "/" + token_ + "/" + std::to_string(nextId_++) + "." + (ext.empty() ? "bin" : ext);
    items_[path] = std::move(r);
    return "http://" + host_ + ":" + std::to_string(port_) + path;
}

namespace {
std::string pathOf(const std::string& url) {
    const size_t scheme = url.find("://");
    const size_t p = url.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    return p == std::string::npos ? url : url.substr(p);
}
} // namespace

void MediaServer::unpublish(const std::string& url) {
    std::shared_ptr<Resource> r;
    {
        std::lock_guard lock(mu_);
        auto it = items_.find(pathOf(url));
        if (it == items_.end()) return;
        r = std::move(it->second);
        items_.erase(it);
    }
    r->cancel();
}

void MediaServer::retainOnly(const std::vector<std::string>& urls) {
    std::vector<std::shared_ptr<Resource>> gone;
    {
        std::lock_guard lock(mu_);
        for (auto it = items_.begin(); it != items_.end();) {
            const bool keep = std::any_of(urls.begin(), urls.end(), [&](const std::string& u) { return pathOf(u) == it->first; });
            if (keep) {
                ++it;
            } else {
                gone.push_back(std::move(it->second));
                it = items_.erase(it);
            }
        }
    }
    for (auto& r : gone) r->cancel();
}

size_t MediaServer::published() const {
    std::lock_guard lock(mu_);
    return items_.size();
}

std::shared_ptr<Resource> MediaServer::find(const std::string& path) const {
    std::lock_guard lock(mu_);
    auto it = items_.find(path);
    return it == items_.end() ? nullptr : it->second;
}

void MediaServer::acceptLoop() {
    const SOCKET ls = static_cast<SOCKET>(listener_);
    while (running_) {
        sockaddr_in peer{};
        SockLen len = sizeof peer;
#ifdef _WIN32
        SOCKET s = accept(ls, reinterpret_cast<sockaddr*>(&peer), &len);
#else
        SOCKET s = accept4(ls, reinterpret_cast<sockaddr*>(&peer), &len, SOCK_CLOEXEC);
#endif
        if (s == INVALID_SOCKET) {
            if (!running_) break;
            Sleep(20);
            continue;
        }
        std::lock_guard lock(mu_);
        // Finished connections go.
        for (auto it = conns_.begin(); it != conns_.end();) {
            if ((*it)->done) {
                if ((*it)->thread.joinable()) (*it)->thread.join();
                it = conns_.erase(it);
            } else {
                ++it;
            }
        }
        if (static_cast<int>(conns_.size()) >= kMaxConnections || !running_) {
            static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ::send(s, busy, sizeof busy - 1, kSendFlags);
            closesocket(s);
            continue;
        }
#ifdef _WIN32
        DWORD rcv = 60'000, snd = 300'000;   // idle keep-alive / a paused device that stopped reading
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv), sizeof rcv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd), sizeof snd);
#else
        setTimeouts(s, 60'000, 300'000);   // idle keep-alive / a paused device that stopped reading
#endif
        BOOL noDelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
        auto c = std::make_shared<Conn>();
        c->s = s;
        conns_.push_back(c);
        c->thread = std::thread([this, c] { serve(c); });
    }
}

void MediaServer::serve(std::shared_ptr<Conn> c) {
    ++connections_;
    ++accepted_;
    const SOCKET s = c->s;
    const std::string peer = peerOf(s);
    std::string in;
    std::vector<uint8_t> chunk(kChunk);
    while (running_) {
        // The request head.
        size_t headEnd;
        bool closed = false;
        while ((headEnd = in.find("\r\n\r\n")) == std::string::npos) {
            if (in.size() > 16 * 1024) {
                closed = true;
                break;
            }
            char buf[4096];
            const int n = ::recv(s, buf, sizeof buf, 0);
            if (n <= 0) {
                closed = true;
                break;
            }
            in.append(buf, static_cast<size_t>(n));
        }
        if (closed) break;
        const std::string head = in.substr(0, headEnd);
        in.erase(0, headEnd + 4);
        Request log;
        log.peer = peer;
        size_t eol = head.find("\r\n");
        const std::string line = head.substr(0, eol);
        const size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
        if (sp1 == std::string::npos || sp2 == sp1) break;
        log.method = line.substr(0, sp1);
        std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
        const std::string version = line.substr(sp2 + 1);
        if (const size_t q = target.find('?'); q != std::string::npos) target.resize(q);
        log.path = target;
        bool keepAlive = version == "HTTP/1.1";
        std::string range;
        int64_t requestBody = 0;
        while (eol != std::string::npos) {
            const size_t start = eol + 2;
            eol = head.find("\r\n", start);
            const std::string h = head.substr(start, eol == std::string::npos ? std::string::npos : eol - start);
            const size_t colon = h.find(':');
            if (colon == std::string::npos) continue;
            const std::string k = lower(trim(h.substr(0, colon)));
            const std::string v = trim(h.substr(colon + 1));
            if (k == "range") range = v;
            else if (k == "connection") keepAlive = lower(v).find("close") == std::string::npos && (keepAlive || lower(v).find("keep-alive") != std::string::npos);
            else if (k == "content-length") requestBody = std::strtoll(v.c_str(), nullptr, 10);
        }
        log.range = range;
        // A body we don't want (no method here takes one): read past it.
        while (requestBody > 0 && static_cast<int64_t>(in.size()) < requestBody) {
            char buf[4096];
            const int n = ::recv(s, buf, sizeof buf, 0);
            if (n <= 0) break;
            in.append(buf, static_cast<size_t>(n));
        }
        if (requestBody > 0) in.erase(0, std::min<size_t>(in.size(), static_cast<size_t>(requestBody)));

        const bool head_ = log.method == "HEAD";
        auto simple = [&](int status, const char* reason) {
            std::string r = "HTTP/1.1 " + std::to_string(status) + " " + reason +
                            "\r\nContent-Length: 0\r\nAccess-Control-Allow-Origin: *\r\nConnection: " +
                            (keepAlive ? "keep-alive" : "close") + "\r\n\r\n";
            log.status = status;
            const bool ok = sendAll(s, r.data(), r.size());
            if (onRequest) onRequest(log);
            return ok;
        };
        if (log.method == "OPTIONS") {
            std::string r = "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, HEAD, "
                            "OPTIONS\r\nAccess-Control-Allow-Headers: Range\r\nAccess-Control-Max-Age: 600\r\nContent-Length: "
                            "0\r\nConnection: " +
                            std::string(keepAlive ? "keep-alive" : "close") + "\r\n\r\n";
            log.status = 204;
            if (!sendAll(s, r.data(), r.size())) break;
            if (onRequest) onRequest(log);
            if (!keepAlive) break;
            continue;
        }
        if (log.method != "GET" && !head_) {
            keepAlive = false;
            simple(405, "Method Not Allowed");
            break;
        }
        auto r = find(target);
        if (!r) {
            if (!simple(404, "Not Found") || !keepAlive) break;
            continue;
        }
        const int64_t total = r->length();
        if (total < 0) {
            keepAlive = false;
            simple(503, "Service Unavailable");
            break;
        }
        int64_t first = 0, last = total - 1;
        bool ranged = false;
        if (!parseRange(range, total, first, last, ranged)) {
            std::string resp = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" + std::to_string(total) +
                               "\r\nContent-Length: 0\r\nConnection: " + (keepAlive ? "keep-alive" : "close") + "\r\n\r\n";
            log.status = 416;
            if (!sendAll(s, resp.data(), resp.size())) break;
            if (onRequest) onRequest(log);
            if (!keepAlive) break;
            continue;
        }
        const std::string type = r->contentType();
        const std::string info = protocolInfoFor(type, true, r->transcoded());
        // contentFeatures = the protocolInfo's fourth field.
        std::string features = info;
        for (int k = 0; k < 3; ++k) features = features.substr(features.find(':') + 1);
        const int64_t count = total > 0 ? last - first + 1 : 0;
        std::string resp = ranged ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n";
        resp += "Content-Type: " + type + "\r\n";
        resp += "Content-Length: " + std::to_string(count) + "\r\n";
        if (ranged) resp += "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(total) + "\r\n";
        resp += "Accept-Ranges: bytes\r\n";
        resp += "transferMode.dlna.org: Streaming\r\n";
        resp += "contentFeatures.dlna.org: " + features + "\r\n";
        resp += "Access-Control-Allow-Origin: *\r\nAccess-Control-Expose-Headers: Content-Length, Content-Range\r\n";
        resp += "Cache-Control: no-store\r\n";
        resp += std::string("Connection: ") + (keepAlive ? "keep-alive" : "close") + "\r\n\r\n";
        log.status = ranged ? 206 : 200;
        if (!sendAll(s, resp.data(), resp.size())) break;
        bool complete = true;
        if (!head_) {
            int64_t at = first;
            while (at <= last && running_) {
                const size_t want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(kChunk), last - at + 1));
                const int64_t n = r->read(at, chunk.data(), want);
                if (n <= 0) {
                    complete = false;
                    break;
                }
                if (!sendAll(s, reinterpret_cast<const char*>(chunk.data()), static_cast<size_t>(n))) {
                    complete = false;
                    break;
                }
                at += n;
                log.bytes += n;
            }
            complete = complete && at > last;
        }
        if (onRequest) onRequest(log);
        if (!complete || !keepAlive) break;
    }
    {
        std::lock_guard lock(mu_);
        shutdown(s, SD_BOTH);
        closesocket(s);
        c->s = INVALID_SOCKET;
    }
    --connections_;
    c->done = true;
}

} // namespace st::app::cast
