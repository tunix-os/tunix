// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Plain TCP control for the SSH transfer benchmark. Serve the same file over
 * a second host-forwarded connection and keep application buffers bounded. */
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Match the SSH post-auth loop's signal-mask and readiness cadence, while
 * omitting encryption, channel framing and the child stdout pipe. */
static int ready(int fd) {
    sigset_t block, previous;
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &block, &previous) < 0)
        return -1;
    int n;
    do {
        n = ppoll(&p, 1, NULL, &previous);
    } while (n < 0 && errno == EINTR);
    if (sigprocmask(SIG_SETMASK, &previous, NULL) < 0)
        return -1;
    return n == 1 && (p.revents & POLLOUT) ? 0 : -1;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int copy_file(int fd, int poll_writes) {
    int file = open("/tmp/ssh-bulk", O_RDONLY);
    if (file < 0)
        return -1;
    static char buffer[32768];
    uint64_t writes = 0, short_writes = 0, write_ns = 0, poll_ns = 0;
    ssize_t n;
    while ((n = read(file, buffer, sizeof(buffer))) > 0) {
        for (ssize_t sent = 0; sent < n;) {
            uint64_t start = poll_writes ? now_ns() : 0;
            if (poll_writes && ready(fd))
                return -1;
            if (poll_writes) {
                uint64_t end = now_ns();
                poll_ns += end - start;
                start = end;
            }
            ssize_t count = write(fd, buffer + sent, n - sent);
            if (poll_writes) {
                write_ns += now_ns() - start;
                ++writes;
                short_writes += count > 0 && count < n - sent;
            }
            if (count < 0 && (errno == EINTR || (poll_writes && errno == EAGAIN)))
                continue;
            if (count <= 0)
                return -1;
            sent += count;
        }
    }
    if (poll_writes) {
        printf("stream profile: writes=%llu short=%llu write_ms=%llu poll_ms=%llu\n",
               (unsigned long long)writes, (unsigned long long)short_writes,
               (unsigned long long)(write_ns / 1000000), (unsigned long long)(poll_ns / 1000000));
        fflush(stdout);
    }
    return n < 0 ? -1 : 0;
}

static int stream(int nodelay, int poll_writes) {
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(2222)};
    int server = socket(AF_INET, SOCK_STREAM, 0);
    int reuse = 1;
    if (server < 0 || setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(server, (struct sockaddr*)&addr, sizeof(addr)) || listen(server, 1))
        return -1;
    puts("plain TCP ready");
    fflush(stdout);
    int fd = accept(server, NULL, NULL);
    if (fd < 0 ||
        (nodelay && setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay))) ||
        (poll_writes && fcntl(fd, F_SETFL, O_NONBLOCK)) || copy_file(fd, poll_writes))
        return -1;
    return shutdown(fd, SHUT_WR);
}

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    const int poll_writes = !strcmp(argv[1], "poll");
    if ((!strcmp(argv[1], "stdout")
             ? copy_file(STDOUT_FILENO, 0)
             : stream(poll_writes || !strcmp(argv[1], "nodelay"), poll_writes)) == 0)
        return 0;
    perror("TCP stream");
    return 1;
}
