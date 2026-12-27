// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Fill the owners' fragmentable output lanes before the first lookup, like
// the desktop's periodic SNTP client. Each independently created socket gets
// a fresh owner selection. Send more than the MTU so this still exercises
// recovery if ordinary short datagrams gain path MTU discovery.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    static const char bytes[4096];
    const struct sockaddr_in host = {.sin_family = AF_INET,
                                     .sin_port = htons(atoi(argv[1])),
                                     .sin_addr.s_addr = inet_addr("10.0.2.2")};
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1)
        return 1;
    for (long i = 0; i < 2 * cpus; ++i) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0 || sendto(fd, bytes, sizeof(bytes), 0, (const struct sockaddr*)&host,
                             sizeof(host)) != sizeof(bytes)) {
            perror("queue UDP before DNS");
            return 1;
        }
        close(fd);
    }
    return 0;
}
