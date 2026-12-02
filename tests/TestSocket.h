#pragma once
// Sockets for the test programs' local servers on Windows and Linux: on Linux the Winsock names the tests use (SOCKET,
// INVALID_SOCKET, closesocket, WSAStartup...) over BSD sockets. Differences that need care:
//   - select(): pass the highest socket + 1 as the first argument (Windows ignores it, Linux needs it);
//   - getsockname / accept lengths: socklen_type;
//   - SO_RCVTIMEO: setRecvTimeout();
//   - WSAStartup() also ignores SIGPIPE on Linux (a send to a closed peer fails instead of killing the test);
//   - closesocket() on Linux shuts the socket down first, so a thread blocked in accept() / recv() on it wakes up as it
//     does on Windows.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

using socklen_type = int;

inline void setRecvTimeout(SOCKET s, unsigned ms) {
    const DWORD v = ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&v), sizeof v);
}
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>

using SOCKET = int;
using socklen_type = socklen_t;
constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SOCKET_ERROR = -1;
struct WSADATA {};
#ifndef MAKEWORD
#define MAKEWORD(a, b) static_cast<unsigned short>((a) | ((b) << 8))
#endif
#ifndef _stricmp
#define _stricmp strcasecmp
#endif
#ifndef SD_BOTH
#define SD_BOTH SHUT_RDWR
#endif

inline int WSAStartup(unsigned short, WSADATA*) {
    std::signal(SIGPIPE, SIG_IGN);
    return 0;
}
inline int WSACleanup() { return 0; }
inline int WSAGetLastError() { return errno; }
inline int closesocket(SOCKET s) {
    ::shutdown(s, SHUT_RDWR);
    return ::close(s);
}
inline void setRecvTimeout(SOCKET s, unsigned ms) {
    timeval tv{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}
#endif
