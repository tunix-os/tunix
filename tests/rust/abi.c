// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stddef.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <termios.h>
#include <tunix/capability.h>

#define LAYOUT(t) sizeof(t), _Alignof(t)
#define FIELD(t, f) LAYOUT(struct t), offsetof(struct t, f)

/* Independent of Clang/bindgen. Also check the flattened union views and
   non-Linux dev_t encoding used by the companion Rust module. */
const size_t* tunix_c_layout(size_t* count) {
    static const size_t fields[] = {
        FIELD(stat, st_size),
        offsetof(struct stat, st_ctim),
        FIELD(dirent, d_name),
        FIELD(sockaddr_in6, sin6_addr),
        FIELD(in6_addr, s6_addr),
        FIELD(sockaddr_un, sun_path),
        FIELD(msghdr, msg_iovlen),
        FIELD(epoll_event, data.u64),
        FIELD(sigaction, sa_sigaction),
        offsetof(struct sigaction, sa_mask),
        offsetof(struct sigaction, sa_flags),
        LAYOUT(siginfo_t),
        LAYOUT(sigset_t),
        LAYOUT(pthread_attr_t),
        LAYOUT(pthread_t),
        LAYOUT(pthread_mutex_t),
        LAYOUT(pthread_cond_t),
        LAYOUT(pthread_rwlock_t),
        LAYOUT(sem_t),
        LAYOUT(posix_spawnattr_t),
        LAYOUT(posix_spawn_file_actions_t),
        FIELD(timespec, tv_nsec),
        FIELD(termios, c_cc),
        FIELD(winsize, ws_xpixel),
        FIELD(ucred, uid),
        FIELD(linger, l_linger),
        FIELD(ip_mreqn, imr_ifindex),
        FIELD(ip_mreq_source, imr_sourceaddr),
        PTHREAD_STACK_MIN,
        POLLRDHUP,
        EPOLLRDHUP,
        O_CLOEXEC,
        SOCK_NONBLOCK,
        TU_RIGHT_TRANSFER,
        EPOLLET,
        TIOCGWINSZ,
    };
    *count = sizeof(fields) / sizeof(fields[0]);
    return fields;
}

uint64_t tunix_c_device(unsigned maj, unsigned min) {
    return makedev(maj, min);
}
