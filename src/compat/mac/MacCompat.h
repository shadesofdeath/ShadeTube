#pragma once
// macOS: the Linux (POSIX / glibc) sources build unchanged with these few shims. Force-included into every C++ / ObjC++
// file of our own targets on macOS only (CMakeLists.txt, ST_MAC); this folder is also on the include path for the
// glibc-only headers (malloc.h, mntent.h). Linux and Windows never see it.
#if defined(__APPLE__) && defined(__cplusplus)

#define __STDC_WANT_LIB_EXT1__ 1   // memset_s
#include <string.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// struct stat: glibc's st_mtim is Darwin's st_mtimespec (same timespec).
#define st_mtim st_mtimespec

// getaddrinfo: no IDN flag on Darwin (the names given are already ASCII / punycode).
#ifndef AI_IDN
#define AI_IDN 0
#endif

// pthread_setname_np: Darwin names only the calling thread (every call here passes pthread_self()).
#define pthread_setname_np(thread, name) pthread_setname_np(name)

// explicit_bzero: Darwin has memset_s, which the compiler may not drop either.
inline void explicit_bzero(void* p, size_t n) { if (p && n) memset_s(p, n, 0, n); }

// socket() / accept4() with SOCK_NONBLOCK | SOCK_CLOEXEC: Darwin sets those with fcntl afterwards.
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0x20000000
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0x10000000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
inline int st_mac_sockflags(int fd, int flags) {
    if (fd < 0) return fd;
    if (flags & SOCK_NONBLOCK) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    if (flags & SOCK_CLOEXEC) fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);   // MSG_NOSIGNAL's job on Linux
    return fd;
}
inline int st_mac_socket(int domain, int type, int protocol) {
    const int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    return st_mac_sockflags(::socket(domain, type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC), protocol), flags);
}
inline int accept4(int fd, sockaddr* addr, socklen_t* len, int flags) {
    return st_mac_sockflags(::accept(fd, addr, len), flags);
}
// Careful: this function-like macro rewrites every three-argument call spelled `socket(`, so a member function or a
// variable of that name called with three arguments (`x.socket(a, b, c)`) would become st_mac_socket too (macOS
// only). Nothing in the tree has one; a new one would need another name, or the call made as `(socket)(...)`.
#define socket(domain, type, protocol) st_mac_socket(domain, type, protocol)

// pipe2(): Darwin has it only from macOS 27 on (the macOS 26 SDK doesn't declare it), so pipe() + fcntl on both ends,
// which also keeps the binary running on older macOS.
inline int st_mac_pipe2(int fds[2], int flags) {
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; ++i) {
        if (flags & O_NONBLOCK) fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
        if (flags & O_CLOEXEC) fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    }
    return 0;
}
#define pipe2(fds, flags) st_mac_pipe2(fds, flags)

#endif

#if defined(__APPLE__) && defined(__cplusplus)
// open(dir, O_TMPFILE): no unnamed temporary files on Darwin; 0 makes the open fail, and the caller falls back to
// mkostemp + unlink.
#ifndef O_TMPFILE
#define O_TMPFILE 0
#endif

// posix_fallocate: F_PREALLOCATE reserves the blocks (a full disk fails here, not later), ftruncate sets the size.
inline int posix_fallocate(int fd, off_t offset, off_t length) {
    fstore_t st{F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0, offset + length, 0};
    if (fcntl(fd, F_PREALLOCATE, &st) == -1) {
        st.fst_flags = F_ALLOCATEALL;
        if (fcntl(fd, F_PREALLOCATE, &st) == -1) return errno;
    }
    return ftruncate(fd, offset + length) == 0 ? 0 : errno;
}

// <net/if_arp.h>: Darwin defines only a few ARPHRD_ types (the /sys/class/net they are compared with doesn't exist).
#include <net/if_arp.h>
#ifndef ARPHRD_PPP
#define ARPHRD_PPP 512
#endif
#ifndef ARPHRD_TUNNEL
#define ARPHRD_TUNNEL 768
#endif
#ifndef ARPHRD_NONE
#define ARPHRD_NONE 0xFFFE
#endif
#endif
