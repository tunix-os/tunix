// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Run unchanged on Tunix and Linux. This is the wakeup primitive GLib
// selects at configure time for main contexts and GCancellable descriptors.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "GVfs failure eventfd line %d: %s errno=%d\n", __LINE__, #expr,        \
                    errno);                                                                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#define ERROR(expr, code) CHECK((expr) == -1 && errno == (code))

static void state(int fd, short expected) {
    struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT};
    CHECK(poll(&p, 1, 0) == 1 && p.revents == expected);
}

static void* producer(void* data) {
    int fd = *(int*)data;
    for (unsigned i = 0; i < 1000; ++i)
        CHECK(!eventfd_write(fd, 1));
    return NULL;
}

int main(void) {
    eventfd_t n = 0;
    ERROR(eventfd(0, O_APPEND), EINVAL);
    int fd = eventfd(3, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK);
    int other = dup(fd);
    CHECK(other >= 0);
    state(fd, POLLIN | POLLOUT);
    ERROR(read(fd, &n, 0), EINVAL);
    ERROR(read(fd, &n, 4), EINVAL);
    ERROR(write(fd, &n, 0), EINVAL);
    ERROR(write(fd, &n, 4), EINVAL);
    eventfd_t pair[2] = {0, 31};
    ERROR(write(fd, pair, sizeof pair), EINVAL);
    CHECK(read(fd, pair, sizeof pair) == sizeof n && pair[0] == 3 && pair[1] == 31);
    CHECK(!eventfd_write(fd, 0));
    state(other, POLLOUT);
    CHECK(!eventfd_write(fd, 3));
    CHECK(!eventfd_write(other, 9));
    CHECK(!eventfd_read(fd, &n) && n == 12);
    state(other, POLLOUT);
    ERROR(eventfd_read(fd, &n), EAGAIN);
    ERROR(eventfd_write(fd, UINT64_MAX), EINVAL);
    CHECK(!eventfd_write(other, UINT64_MAX - 1));
    ERROR(eventfd_write(fd, 1), EAGAIN);
    state(fd, POLLIN);
    CHECK(!eventfd_read(fd, &n) && n == UINT64_MAX - 1);
    CHECK(!close(other));

    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 123};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event));
    CHECK(!epoll_wait(ep, &event, 1, 0));
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(!eventfd_write(fd, 1));
        CHECK(epoll_wait(ep, &event, 1, 1000) == 1 && event.data.u64 == 123);
        CHECK(!eventfd_read(fd, &n) && n == 1);
    }
    CHECK(!close(ep) && !close(fd));

    fd = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    CHECK(fd >= 0);
    CHECK(!eventfd_read(fd, &n) && n == 1);
    CHECK(!eventfd_read(fd, &n) && n == 1);
    ERROR(eventfd_read(fd, &n), EAGAIN);
    CHECK(!close(fd));

    fd = eventfd(0, 0);
    CHECK(fd >= 0 && !eventfd_write(fd, UINT64_MAX - 1));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
        _exit(eventfd_write(fd, 7) ? 1 : 0);
    CHECK(!eventfd_read(fd, &n) && n == UINT64_MAX - 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!eventfd_read(fd, &n) && n == 7);

    pthread_t workers[4];
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!pthread_create(&workers[i], NULL, producer, &fd));
    uint64_t total = 0;
    while (total < 4000) {
        CHECK(!eventfd_read(fd, &n));
        total += n;
    }
    CHECK(total == 4000);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!pthread_join(workers[i], NULL));
    CHECK(!close(fd));
    puts("GVfs eventfd counter, semaphore, poll, epoll, fork and concurrent delivery passed");
    return 0;
}
