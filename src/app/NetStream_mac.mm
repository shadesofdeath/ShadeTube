#include "app/NetStream_linux.h"

#import <Foundation/Foundation.h>
#import <Security/SecPolicy.h>
#import <Security/SecTrust.h>
#import <Security/SecureTransport.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

namespace st::app::net {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int left(int64_t deadline) {
    if (deadline < 0) return -1;
    const int64_t l = deadline - nowMs();
    return l <= 0 ? 0 : static_cast<int>(std::min<int64_t>(l, 1 << 30));
}

int waitFor(int fd, short events, int timeoutMs) {
    for (;;) {
        pollfd p{fd, events, 0};
        const int n = poll(&p, 1, timeoutMs);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        return n == 0 ? 0 : 1;
    }
}

bool isIpLiteral(const std::string& host) {
    in6_addr a6{};
    in_addr a4{};
    return inet_pton(AF_INET, host.c_str(), &a4) == 1 || inet_pton(AF_INET6, host.c_str(), &a6) == 1;
}

std::string osStatusDesc(OSStatus s) {
    @autoreleasepool {
        CFStringRef msg = SecCopyErrorMessageString(s, nullptr);
        if (msg) {
            NSString* ns = (__bridge_transfer NSString*)msg;
            if (ns.UTF8String) return ns.UTF8String;
        }
    }
    return "OSStatus " + std::to_string(static_cast<int>(s));
}

} // namespace

struct Stream::Impl {
    int fd = -1;
    SSLContextRef ssl = nullptr;
    std::mutex sslMutex;
    std::mutex writeMutex;
    std::atomic<bool> down{false};
    std::atomic<bool> peerClosed{false};
    short ioNeed = 0; // POLLIN / POLLOUT requested by SecureTransport callbacks

    ~Impl() {
        if (ssl) CFRelease(ssl);
        if (fd >= 0) ::close(fd);
    }

    static OSStatus sslReadCb(SSLConnectionRef conn, void* data, size_t* dataLength) {
        auto* im = const_cast<Impl*>(static_cast<const Impl*>(conn));
        if (!im || im->down || im->fd < 0) {
            *dataLength = 0;
            return errSSLClosedAbort;
        }
        const size_t wanted = *dataLength;
        size_t total = 0;
        while (total < wanted) {
            const ssize_t n = ::recv(im->fd, static_cast<uint8_t*>(data) + total, wanted - total, MSG_DONTWAIT);
            if (n > 0) {
                total += static_cast<size_t>(n);
                continue;
            }
            if (n == 0) {
                *dataLength = total;
                im->peerClosed = true;
                return total > 0 ? static_cast<OSStatus>(noErr) : static_cast<OSStatus>(errSSLClosedGraceful);
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                *dataLength = total;
                im->ioNeed |= POLLIN;
                return total > 0 ? static_cast<OSStatus>(noErr) : static_cast<OSStatus>(errSSLWouldBlock);
            }
            *dataLength = total;
            return errSSLClosedAbort;
        }
        *dataLength = total;
        return noErr;
    }

    static OSStatus sslWriteCb(SSLConnectionRef conn, const void* data, size_t* dataLength) {
        auto* im = const_cast<Impl*>(static_cast<const Impl*>(conn));
        if (!im || im->down || im->fd < 0) {
            *dataLength = 0;
            return errSSLClosedAbort;
        }
        const size_t wanted = *dataLength;
        size_t total = 0;
        while (total < wanted) {
            const ssize_t n = ::send(im->fd, static_cast<const uint8_t*>(data) + total, wanted - total, MSG_DONTWAIT);
            if (n > 0) {
                total += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                *dataLength = total;
                im->ioNeed |= POLLOUT;
                return total > 0 ? static_cast<OSStatus>(noErr) : static_cast<OSStatus>(errSSLWouldBlock);
            }
            *dataLength = total;
            return errSSLClosedAbort;
        }
        *dataLength = total;
        return noErr;
    }
};

Stream::Stream(int fd) : impl_(std::make_unique<Impl>()) {
    impl_->fd = fd;
    if (fd < 0) {
        impl_->down = true;
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFD, fcntl(fd, F_GETFD, 0) | FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
}

Stream::~Stream() = default;

bool Stream::tls() const { return impl_->ssl != nullptr; }
bool Stream::closed() const { return impl_->down || impl_->peerClosed; }
int Stream::fd() const { return impl_->fd; }

bool Stream::startTls(const std::string& host, bool verify, int timeoutMs, std::string& error) {
    auto& im = *impl_;
    if (im.fd < 0) {
        error = "TLS unavailable";
        return false;
    }
    std::unique_lock lk(im.sslMutex);
    im.ssl = SSLCreateContext(kCFAllocatorDefault, kSSLClientSide, kSSLStreamType);
    if (!im.ssl) {
        error = "SSLCreateContext failed";
        return false;
    }
    SSLSetIOFuncs(im.ssl, Impl::sslReadCb, Impl::sslWriteCb);
    SSLSetConnection(im.ssl, &im);
    SSLSetProtocolVersionMin(im.ssl, kTLSProtocol12);
    if (!host.empty() && !isIpLiteral(host)) {
        SSLSetPeerDomainName(im.ssl, host.c_str(), host.size());
    }
    if (!verify) {
        // Accept self-signed certificates (e.g. Cast devices on LAN).
        SSLSetSessionOption(im.ssl, kSSLSessionOptionBreakOnServerAuth, true);
    } else if (isIpLiteral(host)) {
        // Explicit server-auth verification hook for IP SAN matching.
        SSLSetSessionOption(im.ssl, kSSLSessionOptionBreakOnServerAuth, true);
    }

    const int64_t deadline = nowMs() + timeoutMs;
    for (;;) {
        if (im.down) {
            error = "cancelled";
            return false;
        }
        im.ioNeed = 0;
        const OSStatus st = SSLHandshake(im.ssl);
        if (st == noErr) break;
        if (st == errSSLPeerAuthCompleted) {
            if (!verify) continue;
            SecTrustRef trust = nullptr;
            if (SSLCopyPeerTrust(im.ssl, &trust) != noErr || !trust) {
                error = "TLS certificate trust missing";
                return false;
            }
            @autoreleasepool {
                NSString* h = [NSString stringWithUTF8String:host.c_str()] ?: @"";
                SecPolicyRef policy = SecPolicyCreateSSL(true, (__bridge CFStringRef)h);
                if (policy) {
                    SecTrustSetPolicies(trust, policy);
                    CFRelease(policy);
                }
                CFErrorRef cfErr = nullptr;
                const bool trusted = SecTrustEvaluateWithError(trust, &cfErr);
                CFRelease(trust);
                if (!trusted) {
                    NSError* nsErr = (__bridge_transfer NSError*)cfErr;
                    error = std::string("TLS certificate rejected: ") +
                            (nsErr.localizedDescription.UTF8String ?: "untrusted");
                    return false;
                }
            }
            continue;
        }
        if (st != errSSLWouldBlock) {
            error = "TLS handshake failed (" + osStatusDesc(st) + ")";
            return false;
        }
        const short events = im.ioNeed ? im.ioNeed : POLLIN;
        lk.unlock();
        const int w = waitFor(im.fd, events, left(deadline));
        lk.lock();
        if (w == 0) {
            error = "TLS handshake timed out";
            return false;
        }
        if (w < 0) {
            error = "TLS handshake: socket error";
            return false;
        }
    }
    return true;
}

bool Stream::writeAll(const void* data, size_t size, int timeoutMs) {
    auto& im = *impl_;
    std::lock_guard wl(im.writeMutex);
    const auto* p = static_cast<const uint8_t*>(data);
    const int64_t deadline = timeoutMs < 0 ? -1 : nowMs() + timeoutMs;
    while (size > 0) {
        if (im.down) return false;
        size_t written = 0;
        short wait = 0;
        if (im.ssl) {
            std::lock_guard lk(im.sslMutex);
            im.ioNeed = 0;
            size_t processed = 0;
            const OSStatus st = SSLWrite(im.ssl, p, std::min<size_t>(size, 1 << 20), &processed);
            if (processed > 0) {
                written = processed;
            } else if (st == errSSLWouldBlock) {
                wait = im.ioNeed ? im.ioNeed : POLLOUT;
            } else {
                return false;
            }
        } else {
            const ssize_t n = ::send(im.fd, p, std::min<size_t>(size, 1 << 20), MSG_DONTWAIT);
            if (n > 0) {
                written = static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                wait = POLLOUT;
            } else {
                return false;
            }
        }
        if (written > 0) {
            p += written;
            size -= written;
            continue;
        }
        if (waitFor(im.fd, wait, left(deadline)) <= 0) return false;
    }
    return true;
}

int Stream::read(void* buf, size_t size, int timeoutMs) {
    auto& im = *impl_;
    const int64_t deadline = timeoutMs < 0 ? -1 : nowMs() + timeoutMs;
    for (;;) {
        if (im.down || im.peerClosed) return -1;
        short wait = POLLIN;
        if (im.ssl) {
            std::lock_guard lk(im.sslMutex);
            im.ioNeed = 0;
            size_t processed = 0;
            const OSStatus st = SSLRead(im.ssl, buf, std::min<size_t>(size, 1 << 30), &processed);
            if (processed > 0) return static_cast<int>(processed);
            if (st == errSSLWouldBlock) {
                wait = im.ioNeed ? im.ioNeed : POLLIN;
            } else {
                im.peerClosed = true;
                return -1;
            }
        } else {
            const ssize_t n = ::recv(im.fd, buf, size, MSG_DONTWAIT);
            if (n > 0) return static_cast<int>(n);
            if (n == 0) {
                im.peerClosed = true;
                return -1;
            }
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                im.peerClosed = true;
                return -1;
            }
        }
        const int w = waitFor(im.fd, wait, left(deadline));
        if (w == 0) return 0;
        if (w < 0) return -1;
    }
}

void Stream::shutdown() {
    auto& im = *impl_;
    if (im.down.exchange(true)) return;
    if (im.fd >= 0) ::shutdown(im.fd, SHUT_RDWR);
}

void Stream::shutdownWrite() {
    auto& im = *impl_;
    if (im.down || im.fd < 0) return;
    if (im.ssl) {
        std::lock_guard lk(im.sslMutex);
        SSLClose(im.ssl);
    }
    ::shutdown(im.fd, SHUT_WR);
}

int tcpConnect(const std::string& host, uint16_t port, int timeoutMs, std::string& error, bool ipv4Only) {
    addrinfo hints{};
    hints.ai_family = ipv4Only ? AF_INET : AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_ADDRCONFIG;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        error = "cannot resolve " + host;
        return -1;
    }
    const int64_t deadline = nowMs() + timeoutMs;
    int fd = -1;
    error = "connect failed";
    for (addrinfo* a = res; a && fd < 0; a = a->ai_next) {
        const int s = ::socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, a->ai_protocol);
        if (s < 0) continue;
        int rc = ::connect(s, a->ai_addr, a->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            const int w = waitFor(s, POLLOUT, left(deadline));
            int soErr = 0;
            socklen_t len = sizeof soErr;
            getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &len);
            rc = (w == 1 && soErr == 0) ? 0 : -1;
            if (w == 0) error = "connect timed out";
            else if (soErr) error = std::string("connect refused (") + std::strerror(soErr) + ")";
        } else if (rc != 0) {
            error = std::string("connect failed: ") + std::strerror(errno);
        }
        if (rc == 0) {
            fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) & ~O_NONBLOCK);
            fd = s;
        } else {
            ::close(s);
        }
        if (left(deadline) == 0) break;
    }
    freeaddrinfo(res);
    if (fd >= 0) error.clear();
    return fd;
}

} // namespace st::app::net

#pragma clang diagnostic pop
