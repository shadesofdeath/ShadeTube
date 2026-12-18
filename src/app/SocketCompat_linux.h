#pragma once
// Linux: POSIX sockets under the Winsock names the LAN code uses (app/CastNet, CastDiscovery, CastMedia,
// RemoteServer), so their loops stay one source for both platforms. Included instead of <winsock2.h> on Linux only.
// Differences the callers handle themselves: send() needs MSG_NOSIGNAL (a closed peer must not raise SIGPIPE), the
// address length is socklen_t (SockLen here), SO_RCVTIMEO / SO_SNDTIMEO take a timeval (setTimeouts()).
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

using SOCKET = int;
inline constexpr SOCKET INVALID_SOCKET = -1;
inline constexpr int SOCKET_ERROR = -1;
inline constexpr int SD_RECEIVE = SHUT_RD, SD_SEND = SHUT_WR, SD_BOTH = SHUT_RDWR;
inline constexpr int WSAEWOULDBLOCK = EWOULDBLOCK, WSAEADDRINUSE = EADDRINUSE, WSAEACCES = EACCES, WSAETIMEDOUT = ETIMEDOUT,
                     WSAEINTR = EINTR;
using WSAPOLLFD = pollfd;
using SockLen = socklen_t;
using u_long = unsigned long;
using u_short = unsigned short;
using SHORT = short;
using INT = int;
using ULONG = unsigned long;
using BOOL = int;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

inline int closesocket(SOCKET s) { return ::close(s); }
inline int WSAGetLastError() { return errno; }
inline int WSAPoll(pollfd* fds, unsigned long n, int timeoutMs) { return ::poll(fds, static_cast<nfds_t>(n), timeoutMs); }
// FIONBIO only (what the callers use): O_NONBLOCK on / off, and close-on-exec (Windows' WSA_FLAG_NO_HANDLE_INHERIT).
inline int ioctlsocket(SOCKET s, unsigned long cmd, u_long* arg) {
    if (cmd != static_cast<unsigned long>(FIONBIO) || !arg) return -1;
    fcntl(s, F_SETFD, fcntl(s, F_GETFD, 0) | FD_CLOEXEC);
    const int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(s, F_SETFL, *arg ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}
inline void Sleep(unsigned ms) { usleep(ms * 1000u); }
// SO_RCVTIMEO / SO_SNDTIMEO in milliseconds (Windows takes a DWORD of ms, POSIX a timeval).
inline void setTimeouts(SOCKET s, unsigned recvMs, unsigned sendMs) {
    timeval r{static_cast<time_t>(recvMs / 1000), static_cast<suseconds_t>((recvMs % 1000) * 1000)};
    timeval w{static_cast<time_t>(sendMs / 1000), static_cast<suseconds_t>((sendMs % 1000) * 1000)};
    if (recvMs) setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof r);
    if (sendMs) setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof w);
}
