// Force-included ONLY on non-Apple (Linux) headless bring-up builds.
// Keeps upstream Purplish sources 99% untouched while translating Darwin <-> Linux ABI constants.
#pragma once
#ifndef __APPLE__

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <time.h>

#ifndef st_atimespec
#define st_atimespec st_atim
#endif
#ifndef st_mtimespec
#define st_mtimespec st_mtim
#endif
#ifndef st_ctimespec
#define st_ctimespec st_ctim
#endif
#ifndef st_birthtimespec
#define st_birthtimespec st_ctim
#endif

#ifndef F_RDAHEAD
#define F_RDAHEAD 45
#endif
#ifndef F_NOCACHE
#define F_NOCACHE 48
#endif
#ifndef F_GETPATH
#define F_GETPATH 50
#endif
#ifndef F_FULLFSYNC
#define F_FULLFSYNC 51
#endif

#ifndef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC
#endif

inline uint64_t clock_gettime_nsec_np(clockid_t clk) {
    struct timespec ts{};
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#ifndef MADV_FREE_REUSABLE
#define MADV_FREE_REUSABLE MADV_DONTNEED
#endif
#ifndef MADV_FREE_REUSE
#define MADV_FREE_REUSE MADV_NORMAL
#endif

// Darwin 1-arg pthread_setname_np overload for C++ sources.
inline int pthread_setname_np(const char* name) {
    char buf[16];
    int i = 0;
    for (; i < 15 && name && name[i]; ++i) buf[i] = name[i];
    buf[i] = '\0';
    return ::pthread_setname_np(pthread_self(), buf);
}

namespace linux_compat {

// Translate Darwin open(2) flags to Linux open(2) flags.
inline int darwin_to_linux_oflags(int d) {
    int l = d & 3;  // O_RDONLY=0, O_WRONLY=1, O_RDWR=2 match
    if (d & 0x00000004) l |= O_NONBLOCK;
    if (d & 0x00000008) l |= O_APPEND;
    if (d & 0x00000080) l |= O_SYNC;
    if (d & 0x00000100) l |= O_NOFOLLOW;
    if (d & 0x00000200) l |= O_CREAT;
    if (d & 0x00000400) l |= O_TRUNC;
    if (d & 0x00000800) l |= O_EXCL;
    if (d & 0x00020000) l |= O_NOCTTY;
    if (d & 0x00100000) l |= O_DIRECTORY;
    if (d & 0x01000000) l |= O_CLOEXEC;
    return l;
}

// Translate Linux errno to Darwin/XNU errno (1..34 mostly match except EAGAIN=11->35).
inline int linux_to_darwin_errno(int e) {
    if (e <= 0) return e;
    switch (e) {
    case EAGAIN:          return 35;  // EAGAIN / EWOULDBLOCK
    case EINPROGRESS:     return 36;
    case EALREADY:        return 37;
    case ENOTSOCK:        return 38;
    case EDESTADDRREQ:    return 39;
    case EMSGSIZE:        return 40;
    case EPROTOTYPE:      return 41;
    case ENOPROTOOPT:     return 42;
    case EPROTONOSUPPORT: return 43;
    case ESOCKTNOSUPPORT: return 44;
    case ENOTSUP:         return 45;
    case EPFNOSUPPORT:    return 46;
    case EAFNOSUPPORT:    return 47;
    case EADDRINUSE:      return 48;
    case EADDRNOTAVAIL:   return 49;
    case ENETDOWN:        return 50;
    case ENETUNREACH:     return 51;
    case ENETRESET:       return 52;
    case ECONNABORTED:    return 53;
    case ECONNRESET:      return 54;
    case ENOBUFS:         return 55;
    case EISCONN:         return 56;
    case ENOTCONN:        return 57;
    case ESHUTDOWN:       return 58;
    case ETOOMANYREFS:    return 59;
    case ETIMEDOUT:       return 60;
    case ECONNREFUSED:    return 61;
    case ELOOP:           return 62;
    case ENAMETOOLONG:    return 63;
    case EHOSTDOWN:       return 64;
    case EHOSTUNREACH:    return 65;
    case ENOTEMPTY:       return 66;
    case EDQUOT:          return 69;
    case ESTALE:          return 70;
    case ENOLCK:          return 77;
    case ENOSYS:          return 78;
    case EOVERFLOW:       return 84;
    case ECANCELED:       return 89;
    case EIDRM:           return 90;
    case ENOMSG:          return 91;
    case EILSEQ:          return 92;
    case ENODATA:         return 93;  // ENOATTR on Darwin
    case EBADMSG:         return 94;
    case EMULTIHOP:       return 95;
    case ENOLINK:         return 97;
    case EPROTO:          return 100;
    case EDEADLK:         return 11;  // Darwin EDEADLK = 11
    default:
        // 1..10, 12..34 (except EDEADLK/EAGAIN) match Darwin identically!
        return e;
    }
}

}  // namespace linux_compat
#endif
