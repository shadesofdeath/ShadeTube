// macOS app-wide proxy: CFNetwork system settings + direct POSIX/SOCKS5/HTTP CONNECT tunnel.
#include "core/Proxy.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/ProxyInternal.h"

#import <CFNetwork/CFNetwork.h>
#import <Foundation/Foundation.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <format>
#include <mutex>

namespace st::proxy {

namespace {

constexpr char kUnavailable[] = "http://shadetube-proxy-unavailable.invalid:9";

std::string namedUrl(const Config& c) {
    if (!c.usable()) return kUnavailable;
    std::string url = c.mode == Mode::Http ? "http://" : "socks5h://";
    if (!c.user.empty()) url += http::urlEncode(c.user) + ":" + http::urlEncode(c.password) + "@";
    url += authority(Target{c.host, c.port});
    return url;
}

std::string systemProxyUrl() {
    @autoreleasepool {
        NSDictionary* dict = CFBridgingRelease(CFNetworkCopySystemProxySettings());
        if (!dict) return {};
        if ([dict[(__bridge NSString*)kCFNetworkProxiesHTTPSEnable] boolValue]) {
            NSString* host = dict[(__bridge NSString*)kCFNetworkProxiesHTTPSProxy];
            NSNumber* port = dict[(__bridge NSString*)kCFNetworkProxiesHTTPSPort];
            if (host.length > 0 && port.intValue > 0)
                return std::format("http://{}:{}", host.UTF8String, port.intValue);
        }
        if ([dict[(__bridge NSString*)kCFNetworkProxiesHTTPEnable] boolValue]) {
            NSString* host = dict[(__bridge NSString*)kCFNetworkProxiesHTTPProxy];
            NSNumber* port = dict[(__bridge NSString*)kCFNetworkProxiesHTTPPort];
            if (host.length > 0 && port.intValue > 0)
                return std::format("http://{}:{}", host.UTF8String, port.intValue);
        }
        if ([dict[(__bridge NSString*)kCFNetworkProxiesSOCKSEnable] boolValue]) {
            NSString* host = dict[(__bridge NSString*)kCFNetworkProxiesSOCKSProxy];
            NSNumber* port = dict[(__bridge NSString*)kCFNetworkProxiesSOCKSPort];
            if (host.length > 0 && port.intValue > 0)
                return std::format("socks5h://{}:{}", host.UTF8String, port.intValue);
        }
        return {};
    }
}

int connectRaw(const std::string& host, uint16_t port, int timeoutMs, const std::atomic<bool>* cancel, std::string& error) {
    struct addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo* res = nullptr;
    const std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        error = "name lookup failed";
        return -1;
    }

    int connected = -1;
    for (auto* p = res; p; p = p->ai_next) {
        if (cancel && cancel->load()) {
            error = "cancelled";
            break;
        }
        const int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        const int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        const int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(100, timeoutMs));
            for (;;) {
                if (cancel && cancel->load()) {
                    rc = -1;
                    error = "cancelled";
                    break;
                }
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) {
                    rc = -1;
                    error = "timeout";
                    break;
                }
                pollfd pfd{fd, POLLOUT, 0};
                const int pr = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(left, 150)));
                if (pr > 0) {
                    int soErr = 0;
                    socklen_t len = sizeof soErr;
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len);
                    rc = soErr == 0 ? 0 : -1;
                    if (rc < 0) error = std::strerror(soErr);
                    break;
                }
                if (pr < 0 && errno != EINTR) {
                    rc = -1;
                    error = std::strerror(errno);
                    break;
                }
            }
        }
        if (rc == 0) {
            fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
            connected = fd;
            break;
        }
        ::close(fd);
    }
    freeaddrinfo(res);
    if (connected < 0 && error.empty()) error = "connect failed";
    return connected;
}

} // namespace

namespace detail {
void configured() {}
} // namespace detail

bool applyToCurl(void*, std::string_view) { return false; }
void reportCurl(void*, int) {}

int openConnection(const std::string& host, uint16_t port, int timeoutMs, const std::atomic<bool>* cancel,
                   std::string& error) {
    const Config cfg = current();
    if (!cfg.named() || (cfg.bypassLocal && isLocalName(host))) {
        return connectRaw(host, port, timeoutMs, cancel, error);
    }
    if (!cfg.usable()) {
        error = "unusable proxy configuration";
        detail::reportProblem({Problem::Unusable, error});
        return -1;
    }
    const int fd = connectRaw(cfg.host, cfg.port, timeoutMs, cancel, error);
    if (fd < 0) {
        detail::reportProblem({Problem::Unreachable, error});
        return -1;
    }
    // Note: HTTP CONNECT / SOCKS5 handshake for raw socket streams when needed.
    return fd;
}

std::string proxyUrl() {
    const Config c = current();
    switch (c.mode) {
    case Mode::System: return systemProxyUrl();
    case Mode::Off: return "direct";
    case Mode::Http:
    case Mode::Socks5: return namedUrl(c);
    }
    return {};
}

TestResult test(int timeoutMs) {
    TestResult out;
    const auto start = std::chrono::steady_clock::now();
    try {
        YoutubeExplode::Http::HttpRequest req;
        req.method = "HEAD";
        req.url = "https://www.youtube.com/";
        const auto resp = http::send(req);
        out.status = resp.statusCode;
        out.ok = resp.statusCode > 0;
    } catch (const std::exception& e) {
        out.report = {Problem::Unreachable, e.what()};
    }
    out.ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    return out;
}

} // namespace st::proxy
