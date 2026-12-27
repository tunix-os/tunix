// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/socket_options.h>
#include <sys/uio.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;

struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};

/** Address storage independent of Internet family; alignment permits sockaddr casts. */
struct sockaddr_storage {
    sa_family_t ss_family;
    unsigned char __padding[118];
    uint64_t __align;
};

struct ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};

struct linger {
    int l_onoff, l_linger;
};

struct msghdr {
    void* msg_name;
    socklen_t msg_namelen;
    struct iovec* msg_iov;
    size_t msg_iovlen;
    void* msg_control;
    size_t msg_controllen;
    int msg_flags;
};

struct cmsghdr {
    size_t cmsg_len;
    int cmsg_level, cmsg_type;
};

#define CMSG_ALIGN(n) (((n) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define CMSG_LEN(n) (CMSG_ALIGN(sizeof(struct cmsghdr)) + (n))
#define CMSG_SPACE(n) (CMSG_ALIGN(sizeof(struct cmsghdr)) + CMSG_ALIGN(n))
#define CMSG_DATA(c) ((unsigned char*)(c) + CMSG_ALIGN(sizeof(struct cmsghdr)))

static inline struct cmsghdr* __tunix_cmsg_first(const struct msghdr* message) {
    return message->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr*)message->msg_control
                                                             : (struct cmsghdr*)0;
}

static inline struct cmsghdr* __tunix_cmsg_next(const struct msghdr* message,
                                                const struct cmsghdr* current) {
    uintptr_t base = (uintptr_t)message->msg_control, address = (uintptr_t)current;
    if (address < base || address - base > message->msg_controllen)
        return (struct cmsghdr*)0;
    size_t left = message->msg_controllen - (address - base);
    if (left < sizeof(*current) || current->cmsg_len < sizeof(*current) ||
        current->cmsg_len > left || current->cmsg_len > SIZE_MAX - sizeof(size_t) + 1)
        return (struct cmsghdr*)0;
    size_t next = CMSG_ALIGN(current->cmsg_len);
    return next <= left && left - next >= sizeof(*current) ? (struct cmsghdr*)(address + next)
                                                           : (struct cmsghdr*)0;
}

#define CMSG_FIRSTHDR(m) __tunix_cmsg_first((m))
#define CMSG_NXTHDR(m, c) __tunix_cmsg_next((m), (c))

enum {
    SCM_RIGHTS = TU_SCM_RIGHTS,
    SCM_CREDENTIALS = TU_SCM_CREDENTIALS,
    /* Public request values. Each transport validates flags, socket types
     * and options independently. In particular, naming an option here does
     * not imply that a provider can honor it. */
    MSG_OOB = 1,
    MSG_EOR = 128,
    MSG_CTRUNC = TU_MSG_CTRUNC,
    MSG_CMSG_CLOEXEC = TU_MSG_CMSG_CLOEXEC,
    MSG_PEEK = TU_MSG_PEEK,
    MSG_TRUNC = TU_MSG_TRUNC,
    MSG_DONTWAIT = TU_MSG_DONTWAIT,
    MSG_NOSIGNAL = TU_MSG_NOSIGNAL,
    AF_UNSPEC = 0,
    AF_INET = 2,
    AF_INET6 = 10,
    AF_UNIX = TU_AF_UNIX,
    AF_LOCAL = AF_UNIX,
    SOCK_STREAM = TU_SOCK_STREAM,
    SOCK_DGRAM = 2,
    SOCK_RAW = 3,
    SOCK_RDM = 4,
    SOCK_SEQPACKET = 5,
    SOCK_NONBLOCK = TU_O_NONBLOCK,
    SOCK_CLOEXEC = TU_O_CLOEXEC,
    SOL_SOCKET = TU_SOL_SOCKET,
    SO_REUSEADDR = 2,
    SO_BROADCAST = 6,
    SO_KEEPALIVE = 9,
    SO_OOBINLINE = 10,
    SO_LINGER = 13,
    SO_REUSEPORT = 15,
    SO_RCVTIMEO = 20,
    SO_SNDTIMEO = 21,
    SO_SNDBUF = 7,
    SO_RCVBUF = TU_SO_RCVBUF,
    SO_TYPE = TU_SO_TYPE,
    SO_ACCEPTCONN = TU_SO_ACCEPTCONN,
    SO_ERROR = TU_SO_ERROR,
    SO_PASSCRED = TU_SO_PASSCRED,
    SO_PEERCRED = TU_SO_PEERCRED,
    SHUT_RD = 0,
    SHUT_WR = 1,
    SHUT_RDWR = 2
};

/* Request the current kernel listen-backlog limit. */
#define SOMAXCONN __INT_MAX__

/* Upstream network libraries use preprocessor feature checks for families.
 * Keep these macros aligned with the native ABI values above. */
#define SO_LINGER SO_LINGER
#define SO_PEERCRED SO_PEERCRED
#define MSG_CMSG_CLOEXEC MSG_CMSG_CLOEXEC
#define MSG_NOSIGNAL MSG_NOSIGNAL
#define MSG_DONTWAIT MSG_DONTWAIT
#define SCM_RIGHTS SCM_RIGHTS
#define MSG_CTRUNC MSG_CTRUNC
#define SO_TUNIX_DIRECT_IO TU_SO_DIRECT_IO
#define SO_TUNIX_STREAM_INFO TU_SO_STREAM_INFO
#define AF_UNSPEC 0
#define AF_INET 2
#define AF_INET6 10
#define AF_UNIX 1
#define AF_LOCAL AF_UNIX

#define PF_UNSPEC AF_UNSPEC
#define PF_INET AF_INET
#define PF_INET6 AF_INET6
#define PF_UNIX AF_UNIX
#define PF_LOCAL AF_LOCAL

int socket(int, int, int);
int bind(int, const struct sockaddr*, socklen_t);
int connect(int, const struct sockaddr*, socklen_t);
int listen(int, int);
int accept(int, struct sockaddr*, socklen_t*);
int accept4(int, struct sockaddr*, socklen_t*, int);
int getsockname(int, struct sockaddr*, socklen_t*);
int getpeername(int, struct sockaddr*, socklen_t*);
int setsockopt(int, int, int, const void*, socklen_t);
ssize_t sendto(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
ssize_t recvfrom(int, void*, size_t, int, struct sockaddr*, socklen_t*);
int socketpair(int, int, int, int[2]);
ssize_t send(int, const void*, size_t, int);
ssize_t recv(int, void*, size_t, int);
ssize_t sendmsg(int, const struct msghdr*, int);
ssize_t recvmsg(int, struct msghdr*, int);
int shutdown(int, int);
int getsockopt(int, int, int, void*, socklen_t*);
#ifdef __cplusplus
}
#endif
