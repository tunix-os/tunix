// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define _GNU_SOURCE
/* Isolated native-Linux echo peer for N7 measurements. No Tunix protocol code.
 * The runner creates the network namespace and supplies explicit link addresses.
 * CPU accounting includes all Linux socket/worker work in this process. */
#include <arpa/inet.h>
#include <net/if.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

static int ipv6;
static _Atomic uint64_t packets, connections, bytes;
static _Atomic unsigned active, failed;

struct listener {
    int fd, churn;
};

static void fail(const char* text) {
    perror(text);
    exit(1);
}

static int endpoint(unsigned link, unsigned port, int type) {
    int fd = socket(ipv6 ? AF_INET6 : AF_INET, type | SOCK_CLOEXEC, 0), yes = 1;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) ||
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes)))
        fail("socket");
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_port = htons(port),
                                  .sin_addr = {.s_addr = htonl(0x0a000b02 + link * 256)}};
    struct sockaddr_in6 address6 = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    address6.sin6_addr.s6_addr[0] = 0xfe;
    address6.sin6_addr.s6_addr[1] = 0x80;
    address6.sin6_addr.s6_addr[15] = 2;
    char interface[32];
    snprintf(interface, sizeof(interface), "tunixnic%u", link);
    address6.sin6_scope_id = if_nametoindex(interface);
    if ((ipv6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes))) ||
        bind(fd, ipv6 ? (struct sockaddr*)&address6 : (struct sockaddr*)&address,
             ipv6 ? sizeof(address6) : sizeof(address)))
        fail("bind");
    if (type == SOCK_STREAM && listen(fd, 128))
        fail("listen");
    return fd;
}

static void* datagrams(void* pointer) {
    int fd = (int)(intptr_t)pointer;
    unsigned char data[2048];
    for (;;) {
        struct sockaddr_storage peer;
        socklen_t length = sizeof(peer);
        ssize_t n = recvfrom(fd, data, sizeof(data), 0, (struct sockaddr*)&peer, &length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || sendto(fd, data, n, 0, (struct sockaddr*)&peer, length) != n)
            fail("UDP echo");
        ++packets;
        bytes += (uint64_t)n;
    }
    return NULL;
}

static void* stream(void* pointer) {
    struct listener connection = *(struct listener*)pointer;
    free(pointer);
    unsigned char data[8192];
    size_t churn_bytes = 0;
    struct timeval timeout = {10, 0};
    setsockopt(connection.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(connection.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    for (;;) {
        ssize_t n = read(connection.fd, data, connection.churn ? 64 - churn_bytes : sizeof(data));
        if (n < 0 && errno == EINTR)
            continue;
        if (!n)
            break;
        if (n < 0) {
            ++failed;
            break;
        }
        size_t sent = 0;
        while (sent < (size_t)n) {
            ssize_t out = send(connection.fd, data + sent, n - sent, MSG_NOSIGNAL);
            if (out < 0 && errno == EINTR)
                continue;
            if (out <= 0) {
                ++failed;
                goto done;
            }
            sent += (size_t)out;
        }
        bytes += (uint64_t)n;
        if (connection.churn && (churn_bytes += (size_t)n) == 64) {
            /* Peer initiates FIN so Tunix churn measures connection admission
             * without filling its explicitly bounded TIME_WAIT state budget. */
            if (shutdown(connection.fd, SHUT_WR))
                ++failed;
            break;
        }
    }
done:
    close(connection.fd);
    --active;
    return NULL;
}

static void* acceptor(void* pointer) {
    const struct listener listener = *(struct listener*)pointer;
    for (;;) {
        int fd = accept4(listener.fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0 && errno == EINTR)
            continue;
        if (fd < 0)
            fail("accept");
        if (atomic_fetch_add(&active, 1) >= 256)
            fail("active peer bound");
        struct listener* connection = malloc(sizeof(*connection));
        if (!connection)
            fail("connection allocation");
        *connection = (struct listener){fd, listener.churn};
        pthread_t thread;
        if (pthread_create(&thread, NULL, stream, connection) || pthread_detach(thread))
            fail("thread");
        ++connections;
    }
    return NULL;
}

int main(int argc, char** argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--ipv6")))
        return 2;
    ipv6 = argc == 2;
    static struct listener listeners[4];
    for (unsigned link = 0; link < 2; ++link) {
        pthread_t thread;
        for (unsigned worker = 0; worker < 4; ++worker)
            if (pthread_create(&thread, NULL, datagrams,
                               (void*)(intptr_t)endpoint(link, 9000, SOCK_DGRAM)))
                fail("UDP thread");
        for (unsigned kind = 0; kind < 2; ++kind) {
            struct listener* l = &listeners[link * 2 + kind];
            *l = (struct listener){endpoint(link, 9001 + kind, SOCK_STREAM), kind};
            if (pthread_create(&thread, NULL, acceptor, l))
                fail("accept thread");
        }
    }
    puts("network-bench-peer: ready");
    fflush(stdout);
    char stop;
    if (read(STDIN_FILENO, &stop, 1) != 1)
        return 1;
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage))
        fail("usage");
    printf(
        "network-bench-peer packets=%llu connections=%llu bytes=%llu active=%u failed=%u user_us=%llu system_us=%llu maxrss_kib=%ld\n",
        (unsigned long long)packets, (unsigned long long)connections, (unsigned long long)bytes,
        active, failed,
        (unsigned long long)usage.ru_utime.tv_sec * 1000000 + usage.ru_utime.tv_usec,
        (unsigned long long)usage.ru_stime.tv_sec * 1000000 + usage.ru_stime.tv_usec,
        usage.ru_maxrss);
    return failed ? 1 : 0;
}
