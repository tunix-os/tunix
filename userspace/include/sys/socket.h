#pragma once
#include <tunix.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;

struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};

struct ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};

enum {
    MSG_PEEK = TU_MSG_PEEK,
    MSG_TRUNC = TU_MSG_TRUNC,
    MSG_DONTWAIT = TU_MSG_DONTWAIT,
    MSG_NOSIGNAL = TU_MSG_NOSIGNAL,
    AF_UNIX = TU_AF_UNIX,
    AF_LOCAL = AF_UNIX,
    SOCK_STREAM = TU_SOCK_STREAM,
    SOCK_DGRAM = 2,
    SOCK_SEQPACKET = 5,
    SOCK_NONBLOCK = TU_O_NONBLOCK,
    SOCK_CLOEXEC = TU_O_CLOEXEC,
    SOL_SOCKET = TU_SOL_SOCKET,
    SO_TYPE = TU_SO_TYPE,
    SO_ERROR = TU_SO_ERROR,
    SO_PEERCRED = TU_SO_PEERCRED,
    SHUT_RD = 0,
    SHUT_WR = 1,
    SHUT_RDWR = 2
};

int socketpair(int, int, int, int[2]);
ssize_t send(int, const void*, size_t, int);
ssize_t recv(int, void*, size_t, int);
int shutdown(int, int);
int getsockopt(int, int, int, void*, socklen_t*);
#ifdef __cplusplus
}
#endif
