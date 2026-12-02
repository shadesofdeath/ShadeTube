#include "app/CastDiscovery.h"

#include "app/CastNet.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using SockLen = int;
#else
#include "app/SocketCompat_linux.h"
#endif

#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <set>
#include <thread>

namespace st::app::cast {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Sock {
    SOCKET s = INVALID_SOCKET;
    bool mdns = false;
    std::string ip;   // the interface
    ~Sock() {
        if (s != INVALID_SOCKET) closesocket(s);
    }
};

SOCKET udpOn(const std::string& ip) {
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#else
    SOCKET s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
#endif
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    in_addr iface{};
    inet_pton(AF_INET, ip.c_str(), &iface);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&iface), sizeof iface);
#ifdef _WIN32
    DWORD ttl = 2;
#else
    int ttl = 2;
#endif
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof ttl);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    return s;
}

void sendTo(SOCKET s, const char* host, uint16_t port, const void* data, size_t size) {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    inet_pton(AF_INET, host, &to.sin_addr);
    sendto(s, static_cast<const char*>(data), static_cast<int>(size), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
}

} // namespace

std::optional<Device> describe(const std::string& location, std::string* error) {
    const HttpResult r = httpRequest("GET", location, {{"Accept", "text/xml, application/xml"}}, {}, 3000, 256 * 1024);
    if (r.status != 200) {
        if (error) *error = r.status ? "HTTP " + std::to_string(r.status) : r.error;
        return std::nullopt;
    }
    auto d = parseDescription(r.body, location);
    if (!d && error) *error = "not a media renderer";
    return d;
}

std::vector<Device> discover(const ScanOptions& o, const std::function<void(const Device&)>& onDevice,
                             const std::atomic<bool>* cancel) {
    WinsockScope wsa;
    std::vector<Device> found;
    std::set<std::string> ids;
    auto add = [&](Device d) {
        if (d.id.empty() || !ids.insert(d.id).second) return;
        if (onDevice) onDevice(d);
        found.push_back(std::move(d));
    };

    const std::vector<std::string> ifaces = o.interfaces.empty() ? interfaceAddresses() : o.interfaces;
    std::vector<std::unique_ptr<Sock>> socks;
    for (const auto& ip : ifaces) {
        if (o.ssdp) {
            auto s = std::make_unique<Sock>();
            s->s = udpOn(ip);
            s->ip = ip;
            if (s->s != INVALID_SOCKET) socks.push_back(std::move(s));
        }
        if (o.mdns) {
            auto s = std::make_unique<Sock>();
            s->s = udpOn(ip);
            s->ip = ip;
            s->mdns = true;
            if (s->s != INVALID_SOCKET) socks.push_back(std::move(s));
        }
    }
    if (socks.empty()) return found;

    const std::string searchRenderer = ssdpSearch(kMediaRenderer, 2);
    const std::string searchSonos = ssdpSearch(kZonePlayer, 2);
    const std::vector<uint8_t> query = dnsQuery(kCastService);
    auto sendAll = [&]() {
        for (auto& s : socks) {
            if (s->mdns) {
                sendTo(s->s, kMdnsAddress, kMdnsPort, query.data(), query.size());
            } else {
                sendTo(s->s, kSsdpAddress, kSsdpPort, searchRenderer.data(), searchRenderer.size());
                sendTo(s->s, kSsdpAddress, kSsdpPort, searchSonos.data(), searchSonos.size());
            }
        }
    };

    // Descriptions are fetched on their own threads; finished ones are collected here.
    std::mutex mu;
    std::deque<Device> described;
    std::vector<std::thread> fetchers;
    std::set<std::string> locations;   // asked for already
    std::set<std::string> uuids;       // UPnP devices already asked for (a device answers once per search target)

    const int64_t start = nowMs();
    const int64_t end = start + std::max(500, o.durationMs);
    int64_t nextSend = start;
    int sends = 0;
    std::vector<WSAPOLLFD> fds(socks.size());
    char buf[9000];
    while (nowMs() < end && !(cancel && cancel->load())) {
        if (sends < 3 && nowMs() >= nextSend) {   // UDP gets lost: three rounds, a second apart
            sendAll();
            ++sends;
            nextSend = nowMs() + 1000;
        }
        for (size_t i = 0; i < socks.size(); ++i) fds[i] = {socks[i]->s, POLLRDNORM, 0};
        const int n = WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), 100);
        if (n > 0) {
            for (size_t i = 0; i < socks.size(); ++i) {
                if (!(fds[i].revents & POLLRDNORM)) continue;
                for (;;) {
                    sockaddr_in from{};
                    SockLen fromLen = sizeof from;
                    const int got = static_cast<int>(recvfrom(socks[i]->s, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fromLen));
                    if (got <= 0) break;
                    char fromIp[INET_ADDRSTRLEN] = {};
                    inet_ntop(AF_INET, &from.sin_addr, fromIp, sizeof fromIp);
                    if (socks[i]->mdns) {
                        const auto m = parseDns(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(got));
                        if (!m || !m->response) continue;
                        for (auto& d : castDevicesFrom(*m, fromIp)) add(std::move(d));
                    } else {
                        const auto r = parseSsdpReply(std::string_view(buf, static_cast<size_t>(got)));
                        if (!r) continue;
                        const std::string uuid = r->uuid();
                        if (!uuid.empty() && !uuids.insert(uuid).second) continue;
                        if (!locations.insert(r->location).second) continue;
                        if (fetchers.size() >= 32) continue;
                        fetchers.emplace_back([&mu, &described, loc = r->location] {
                            if (auto d = describe(loc)) {
                                std::lock_guard lock(mu);
                                described.push_back(std::move(*d));
                            }
                        });
                    }
                }
            }
        }
        std::deque<Device> ready;
        {
            std::lock_guard lock(mu);
            ready.swap(described);
        }
        for (auto& d : ready) add(std::move(d));
    }
    for (auto& t : fetchers) t.join();   // each ends within its HTTP timeout
    for (auto& d : described) add(std::move(d));
    return found;
}

} // namespace st::app::cast
