// A TCP / TLS stream on Linux (see NetStream_linux.h).
#include "app/NetStream_linux.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <atomic>
#include <cstdlib>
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

namespace st::app::net {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Remaining time of a deadline for poll(): -1 = none.
int left(int64_t deadline) {
    if (deadline < 0) return -1;
    const int64_t l = deadline - nowMs();
    return l <= 0 ? 0 : static_cast<int>(std::min<int64_t>(l, 1 << 30));
}

// 1 = ready, 0 = timeout, -1 = error.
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

SSL_CTX* context(bool verify) {
    static std::once_flag once;
    static SSL_CTX* verifying = nullptr;
    static SSL_CTX* trusting = nullptr;
    std::call_once(once, [] {
        for (int i = 0; i < 2; ++i) {
            SSL_CTX* c = SSL_CTX_new(TLS_client_method());
            if (!c) continue;
            SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
            SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
            if (i == 0) {
#ifdef __ANDROID__   // OpenSSL ignores SSL_CERT_FILE in an app (AT_SECURE): the bundle main_android.cpp writes
                if (const char* ca = std::getenv("SSL_CERT_FILE")) SSL_CTX_load_verify_locations(c, ca, nullptr);
#else
                SSL_CTX_set_default_verify_paths(c);
#endif
                SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
                verifying = c;
            } else {
                SSL_CTX_set_verify(c, SSL_VERIFY_NONE, nullptr);
                trusting = c;
            }
        }
    });
    return verify ? verifying : trusting;
}

std::string sslError(const char* what) {
    std::string s = what;
    if (const unsigned long e = ERR_get_error()) {
        char buf[256];
        ERR_error_string_n(e, buf, sizeof buf);
        s += std::string(": ") + buf;
    }
    ERR_clear_error();
    return s;
}

} // namespace

struct Stream::Impl {
    int fd = -1;
    SSL* ssl = nullptr;
    std::mutex sslMutex;     // every OpenSSL call on `ssl`
    std::mutex writeMutex;   // one writer at a time (a message is never interleaved)
    std::atomic<bool> down{false};
    std::atomic<bool> peerClosed{false};

    ~Impl() {
        if (ssl) SSL_free(ssl);
        if (fd >= 0) ::close(fd);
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
}

Stream::~Stream() = default;

bool Stream::tls() const { return impl_->ssl != nullptr; }
bool Stream::closed() const { return impl_->down || impl_->peerClosed; }
int Stream::fd() const { return impl_->fd; }

bool Stream::startTls(const std::string& host, bool verify, int timeoutMs, std::string& error) {
    auto& im = *impl_;
    SSL_CTX* ctx = context(verify);
    if (!ctx || im.fd < 0) {
        error = "TLS unavailable";
        return false;
    }
    std::unique_lock lk(im.sslMutex);
    im.ssl = SSL_new(ctx);
    if (!im.ssl || SSL_set_fd(im.ssl, im.fd) != 1) {
        error = sslError("SSL_new");
        return false;
    }
    const bool ip = isIpLiteral(host);
    if (!host.empty() && !ip) SSL_set_tlsext_host_name(im.ssl, host.c_str());
    if (verify) {
        X509_VERIFY_PARAM* param = SSL_get0_param(im.ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        const int ok = ip ? X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str()) : X509_VERIFY_PARAM_set1_host(param, host.c_str(), 0);
        if (ok != 1) {
            error = "TLS: bad host name";
            return false;
        }
    }
    const int64_t deadline = nowMs() + timeoutMs;
    for (;;) {
        if (im.down) {
            error = "cancelled";
            return false;
        }
        ERR_clear_error();
        const int r = SSL_connect(im.ssl);
        if (r == 1) break;
        const int e = SSL_get_error(im.ssl, r);
        short events = 0;
        if (e == SSL_ERROR_WANT_READ) events = POLLIN;
        else if (e == SSL_ERROR_WANT_WRITE) events = POLLOUT;
        else {
            const long v = SSL_get_verify_result(im.ssl);
            error = v != X509_V_OK ? std::string("TLS certificate rejected: ") + X509_verify_cert_error_string(v)
                                   : sslError("TLS handshake failed");
            return false;
        }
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
        ssize_t n = 0;
        short wait = 0;
        if (im.ssl) {
            std::lock_guard lk(im.sslMutex);
            ERR_clear_error();
            const int r = SSL_write(im.ssl, p, static_cast<int>(std::min<size_t>(size, 1 << 20)));
            if (r > 0) n = r;
            else {
                const int e = SSL_get_error(im.ssl, r);
                if (e == SSL_ERROR_WANT_WRITE) wait = POLLOUT;
                else if (e == SSL_ERROR_WANT_READ) wait = POLLIN;
                else return false;
            }
        } else {
            n = ::send(im.fd, p, std::min<size_t>(size, 1 << 20), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
                n = 0;
                wait = POLLOUT;
            }
        }
        if (n > 0) {
            p += n;
            size -= static_cast<size_t>(n);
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
            ERR_clear_error();
            const int r = SSL_read(im.ssl, buf, static_cast<int>(std::min<size_t>(size, 1 << 30)));
            if (r > 0) return r;
            const int e = SSL_get_error(im.ssl, r);
            if (e == SSL_ERROR_WANT_WRITE) wait = POLLOUT;
            else if (e != SSL_ERROR_WANT_READ) {
                im.peerClosed = true;   // close_notify, a reset or a protocol error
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
        SSL_shutdown(im.ssl);   // our close_notify (non-blocking: sent or dropped)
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
            fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) & ~O_NONBLOCK);   // blocking, as the callers expect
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
