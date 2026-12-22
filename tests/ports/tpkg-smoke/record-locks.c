// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static void check(int result, int line) {
    if (!result) {
        fprintf(stderr, "record lock fixture failed at line %d (errno %d)\n", line, errno);
        exit(1);
    }
}

#define CHECK(result) check((result), __LINE__)

static void interrupted(int signal_number) {
    (void)signal_number;
}

static void test_interrupt(int fd) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct sigaction action = {0};
        action.sa_handler = interrupted;
        CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGALRM, &action, NULL));
        alarm(1);
        struct flock probe = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 12, .l_len = 1};
        CHECK(fcntl(fd, F_SETLKW, &probe) < 0 && errno == EINTR);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
}

static void test_deadlock(int first, int second) {
    struct flock a = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1};
    struct flock b = a;
    b.l_start = 1;
    CHECK(!fcntl(first, F_SETLK, &a));
    int ready[2];
    CHECK(!pipe(ready));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!close(ready[0]));
        CHECK(!fcntl(second, F_SETLK, &b));
        CHECK(write(ready[1], "r", 1) == 1);
        if (fcntl(first, F_SETLKW, &a) < 0) {
            CHECK(errno == EDEADLK);
            _exit(2);
        }
        _exit(0);
    }
    CHECK(!close(ready[1]));
    char marker;
    CHECK(read(ready[0], &marker, 1) == 1 && marker == 'r');
    // Either side can close the cycle. The other side must make progress once
    // the loser releases its original lock.
    int result = fcntl(second, F_SETLKW, &b);
    CHECK(result == 0 || errno == EDEADLK);
    a.l_type = F_UNLCK;
    a.l_len = 0;
    CHECK(!fcntl(first, F_SETLK, &a));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == (result == 0 ? 2 : 0));
    CHECK(!close(ready[0]));
}

static void test_range_growth(int fd) {
    enum { ranges = 2304 };
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    for (unsigned i = 0; i < ranges; ++i) {
        lock.l_start = 64 + 2 * i;
        CHECK(!fcntl(fd, F_SETLK, &lock));
    }
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!fcntl(fd, F_GETLK, &lock) && lock.l_type == F_WRLCK &&
              lock.l_start == 64 + 2 * (ranges - 1) && lock.l_pid == getppid());
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    lock.l_type = F_UNLCK;
    lock.l_start = 0;
    lock.l_len = 0;
    CHECK(!fcntl(fd, F_SETLK, &lock));
}

struct wait_case {
    int fd, ready;
};

static void* wait_on_inode(void* opaque) {
    struct wait_case* item = opaque;
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(write(item->ready, "r", 1) == 1);
    CHECK(!fcntl(item->fd, F_SETLKW, &lock));
    return NULL;
}

static void test_wait_growth(void) {
    enum { channels = 144 };
    struct wait_case items[channels];
    int event[2];
    CHECK(!pipe(event));
    for (unsigned i = 0; i < channels; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/home/record-wait-%u", i);
        const int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0 && !unlink(path));
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        CHECK(!fcntl(fd, F_SETLK, &lock));
        items[i] = (struct wait_case){fd, event[1]};
    }

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!close(event[0]));
        pthread_t workers[channels];
        for (unsigned i = 0; i < channels; ++i)
            CHECK(!pthread_create(&workers[i], NULL, wait_on_inode, &items[i]));
        for (unsigned i = 0; i < channels; ++i)
            CHECK(!pthread_join(workers[i], NULL));
        _exit(0);
    }

    CHECK(!close(event[1]));
    for (unsigned i = 0; i < channels; ++i) {
        char marker;
        CHECK(read(event[0], &marker, 1) == 1 && marker == 'r');
    }
    // Keep each inode contended until the last announced wait enters the kernel.
    usleep(200000);
    for (unsigned i = 0; i < channels; ++i)
        CHECK(!close(items[i].fd));
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!close(event[0]));
}

void record_locks(void) {
    const char *path = "/home/record-lock", *alias = "/home/record-alias";
    unlink(alias);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && !link(path, alias) && !ftruncate(fd, 24));
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_END, .l_start = -4, .l_len = -10};
    CHECK(!fcntl(fd, F_SETLK, &lock)); // [10,20)
    struct flock gap = {.l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = 14, .l_len = 2};
    CHECK(!fcntl(fd, F_SETLK, &gap)); // Split into [10,14) and [16,20).

    test_interrupt(fd);

    int event[2];
    CHECK(!pipe(event));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(event[0]);
        // Closing a descriptor in a new process cannot release the parent's lock.
        CHECK(!close(fd));
        int other = open(alias, O_RDWR);
        CHECK(other >= 0);
        struct flock probe = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 12, .l_len = 1};
        CHECK(fcntl(other, F_SETLK, &probe) < 0 && errno == EAGAIN);
        CHECK(!fcntl(other, F_GETLK, &probe) && probe.l_type == F_WRLCK && probe.l_start == 10 &&
              probe.l_len == 4 && probe.l_pid == getppid());
        probe.l_type = F_WRLCK;
        probe.l_start = 14;
        probe.l_len = 1;
        CHECK(!fcntl(other, F_SETLK, &probe));
        CHECK(write(event[1], "w", 1) == 1);
        probe.l_start = 16;
        CHECK(!fcntl(other, F_SETLKW, &probe));
        _exit(0);
    }
    close(event[1]);
    char marker;
    CHECK(read(event[0], &marker, 1) == 1 && marker == 'w');
    // Closing an independent open description retires locks for this file.
    int other = open(alias, O_RDONLY);
    CHECK(other >= 0 && !close(other));
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!fcntl(fd, F_SETLK, &lock)); // The child's process exit released its ranges.
    test_deadlock(fd, fd);
    // Per-inode notification still needs a process-wide dependency graph:
    // A waits for B on one inode while B waits for A on the other.
    int second = open("/home/record-second", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(second >= 0);
    test_deadlock(fd, second);
    CHECK(!close(second) && !unlink("/home/record-second"));
    test_range_growth(fd);
    test_wait_growth();
    CHECK(!close(fd));
    CHECK(!close(event[0]));
    CHECK(!unlink(alias) && !unlink(path));
}
