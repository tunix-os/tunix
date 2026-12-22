// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Small native peer application for TCP interoperability, not protocol code.
 * The tested OS supplies its own sockets, TCP, IP and Ethernet implementation. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* FreeBSD getty revokes descriptors opened before login startup. Reopen the
 * serial device for each evidence record rather than retaining /dev/console. */
static void report(const char* message) {
#ifdef __FreeBSD__
    int fd = open("/dev/ttyu0", O_WRONLY | O_NOCTTY);
#else
    int fd = dup(STDOUT_FILENO);
#endif
    if (fd < 0)
        exit(1);
    size_t length = strlen(message);
    if (write(fd, message, length) != (ssize_t)length)
        exit(1);
    close(fd);
}

static void fail(const char* operation) {
    perror(operation);
    exit(1);
}

static void serve(unsigned link, unsigned count, int ipv6) {
    int listener = socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
        fail("socket");
    struct sockaddr_in address;
    struct sockaddr_in6 address6;
    memset(&address, 0, sizeof(address));
    memset(&address6, 0, sizeof(address6));
#ifdef __FreeBSD__
    address.sin_len = sizeof(address);
    address6.sin6_len = sizeof(address6);
#endif
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(0x0a000b02 + link * 256);
    address.sin_port = htons(9001);
    address6.sin6_family = AF_INET6;
    address6.sin6_port = htons(9001);
    address6.sin6_addr.s6_addr[0] = 0xfd;
    address6.sin6_addr.s6_addr[1] = 0x42;
    address6.sin6_addr.s6_addr[3] = (unsigned char)(link + 1);
    address6.sin6_addr.s6_addr[15] = 2;
    int reuse = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        (ipv6 && setsockopt(listener, IPPROTO_IPV6, IPV6_V6ONLY, &reuse, sizeof(reuse))) ||
        bind(listener, ipv6 ? (struct sockaddr*)&address6 : (struct sockaddr*)&address,
             ipv6 ? sizeof(address6) : sizeof(address)) ||
        listen(listener, 8))
        fail("listen");
    char record[128];
    snprintf(record, sizeof(record), "tcp-os-peer: ready link=%u family=%u\n", link, ipv6 ? 6 : 4);
    report(record);
    for (unsigned round = 0; round < count; ++round) {
        int connection = accept(listener, NULL, NULL);
        if (connection < 0)
            fail("accept");
        unsigned char data[6001];
        size_t used = 0;
        for (;;) {
            ssize_t size = read(connection, data + used, sizeof(data) - used);
            if (size < 0)
                fail("read");
            if (!size)
                break;
            used += (size_t)size;
            if (used > 6000)
                fail("stream bound");
        }
        if (used != 6000)
            fail("stream length");
        for (size_t i = 0; i < used; ++i)
            if (data[i] != i % 251)
                fail("stream data");
        size_t sent = 0;
        while (sent < used) {
            ssize_t size = write(connection, data + sent, used - sent);
            if (size <= 0)
                fail("write");
            sent += (size_t)size;
        }
        if (shutdown(connection, SHUT_WR) || close(connection))
            fail("close");
        snprintf(record, sizeof(record),
                 "tcp-os-peer: complete link=%u family=%u stream=%u bytes=%zu\n", link,
                 ipv6 ? 6 : 4, round + 1, used);
        report(record);
    }
    close(listener);
}

int main(void) {
    pid_t children[4];
    for (unsigned i = 0; i < 4; ++i) {
        children[i] = fork();
        if (children[i] < 0)
            fail("fork");
        if (!children[i]) {
            const unsigned link = i % 2;
            serve(link, link ? 1 : 2, i >= 2);
            return 0;
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        int status;
        if (waitpid(children[i], &status, 0) != children[i] || !WIFEXITED(status) ||
            WEXITSTATUS(status))
            return 1;
    }
    report("tcp-os-peer: all streams passed\n");
    return 0;
}
