// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Minimal TCP stream client for native shell pipelines and diagnostic log upload.
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

namespace {
struct Buffer {
    unsigned char data[32768];
    size_t at = 0, end = 0;

    bool empty() const {
        return at == end;
    }

    void consumed(size_t count) {
        at += count;
        if (empty())
            at = end = 0;
    }
};

bool number(const char* text, unsigned limit, unsigned& output) {
    if (!*text)
        return false;
    unsigned value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || value > (limit - unsigned(*text - '0')) / 10)
            return false;
        value = value * 10 + unsigned(*text - '0');
    }
    output = value;
    return value != 0;
}

uint64_t now() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value))
        return UINT64_MAX;
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int wait(pollfd* descriptors, unsigned count, uint64_t deadline) {
    for (;;) {
        const auto time = now();
        if (time == UINT64_MAX)
            return -1;
        if (time >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }
        const auto remaining = (deadline - time + 999999) / 1000000;
        const int result = poll(descriptors, count, int(remaining));
        if (result > 0)
            return result;
        if (result < 0 && errno != EINTR)
            return -1;
    }
}

bool transfer(int socket, unsigned timeout) {
    // Native task stacks are deliberately small. Keep the duplex payloads on
    // the heap rather than spending 64 KiB before entering libc/socket code.
    struct Storage {
        Buffer* data = static_cast<Buffer*>(calloc(2, sizeof(Buffer)));

        ~Storage() {
            free(data);
        }
    } storage;

    if (!storage.data)
        return false;
    auto& outgoing = storage.data[0];
    auto& incoming = storage.data[1];
    bool input = true, peer = true, closed_write = false;
    uint64_t deadline = now() + uint64_t(timeout) * 1000000000;
    for (;;) {
        if (!input && outgoing.empty() && !closed_write) {
            if (shutdown(socket, SHUT_WR))
                return false;
            closed_write = true;
        }
        if (closed_write && !peer && incoming.empty())
            return true;
        pollfd fds[3]{
            {input && outgoing.empty() ? 0 : -1, POLLIN, 0},
            {peer || !outgoing.empty() ? socket : -1,
             short((peer && incoming.empty() ? POLLIN : 0) | (!outgoing.empty() ? POLLOUT : 0)), 0},
            {!incoming.empty() ? 1 : -1, POLLOUT, 0}};
        if (wait(fds, 3, deadline) < 0)
            return false;
        bool progress = false;
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            const auto count = read(0, outgoing.data, sizeof(outgoing.data));
            if (count > 0) {
                outgoing.end = size_t(count);
                progress = true;
            } else if (!count) {
                input = false;
                progress = true;
            } else if (errno != EINTR && errno != EAGAIN)
                return false;
        }
        if (!outgoing.empty() && (fds[1].revents & (POLLOUT | POLLHUP))) {
            const auto count = send(socket, outgoing.data + outgoing.at, outgoing.end - outgoing.at,
                                    MSG_DONTWAIT | MSG_NOSIGNAL);
            if (count > 0) {
                outgoing.consumed(size_t(count));
                progress = true;
            } else if (count < 0 && errno != EINTR && errno != EAGAIN)
                return false;
        }
        if (peer && incoming.empty() && (fds[1].revents & (POLLIN | POLLHUP))) {
            const auto count = recv(socket, incoming.data, sizeof(incoming.data), MSG_DONTWAIT);
            if (count > 0) {
                incoming.end = size_t(count);
                progress = true;
            } else if (!count) {
                peer = false;
                progress = true;
            } else if (errno != EINTR && errno != EAGAIN)
                return false;
        }
        if (fds[2].revents & POLLOUT) {
            const auto count = write(1, incoming.data + incoming.at, incoming.end - incoming.at);
            if (count > 0) {
                incoming.consumed(size_t(count));
                progress = true;
            } else if (count < 0 && errno != EINTR && errno != EAGAIN)
                return false;
        }
        if ((fds[0].revents & (POLLERR | POLLNVAL)) ||
            (fds[2].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            errno = EIO;
            return false;
        }
        if (fds[1].revents & (POLLERR | POLLNVAL)) {
            int error = 0;
            socklen_t bytes = sizeof(error);
            if (!getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &bytes))
                errno = error ? error : EIO;
            return false;
        }
        if (progress)
            deadline = now() + uint64_t(timeout) * 1000000000;
    }
}
}

int netcat_main(int argc, char** argv) {
    unsigned timeout = 30, at = 1;
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts(
            "usage: netcat [-w SECONDS] IPv4 PORT\nStreams stdin to TCP and TCP to stdout; stdin EOF sends FIN.\n-w sets connect/idle timeout (1..3600 seconds, default 30). No listen/UDP/TLS mode.");
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "-w")) {
        if (!number(argv[2], 3600, timeout))
            return 2;
        at = 3;
    }
    unsigned port;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    if (argc != int(at + 2) || !number(argv[at + 1], 65535, port) ||
        inet_pton(AF_INET, argv[at], &address.sin_addr) != 1) {
        fputs("usage: netcat [-w SECONDS] IPv4 PORT\n", stderr);
        return 2;
    }
    address.sin_port = htons(uint16_t(port));
    // Refuse closed standard streams before socket() can reuse their numbers.
    if (fcntl(0, F_GETFL) < 0 || fcntl(1, F_GETFL) < 0) {
        perror("netcat: standard stream");
        return 1;
    }
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("netcat: socket");
        return 1;
    }
    bool okay = false;
    if (!connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)))
        okay = true;
    else if (errno == EINPROGRESS) {
        pollfd event{fd, POLLOUT, 0};
        if (wait(&event, 1, now() + uint64_t(timeout) * 1000000000) >= 0) {
            int error = 0;
            socklen_t bytes = sizeof(error);
            okay = !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &bytes) && !error;
            if (error)
                errno = error;
        }
    }
    if (okay) {
        // No reconnection/replay: a failure may follow delivery of a prefix.
        const auto old = signal(SIGPIPE, SIG_IGN);
        okay = transfer(fd, timeout);
        signal(SIGPIPE, old);
    }
    const auto error = errno;
    close(fd);
    if (!okay) {
        errno = error;
        perror("netcat");
    }
    return okay ? 0 : 1;
}

#ifdef NETCAT_STANDALONE
int main(int argc, char** argv) {
    return netcat_main(argc, argv);
}
#endif
