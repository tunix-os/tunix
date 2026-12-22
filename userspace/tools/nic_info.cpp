// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/nic/protocol.hpp"
#include <tunix.h>
#include <tunix/service.h>
#include <tunix/internal/account_ids.hpp>
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    const bool latency = argc == 2 && !strcmp(argv[1], "--rx-latency");
    const bool counters = argc == 2 && !strcmp(argv[1], "--counters");
    const bool statistics = argc == 2 && !strcmp(argv[1], "--stats");
    const bool moderation = (argc == 2 || argc == 3) && !strcmp(argv[1], "--moderation");
    const bool pressure = (argc == 2 || argc == 3) && !strcmp(argv[1], "--rx-pressure");
    if (pressure && argc == 3 && strcmp(argv[2], "on") && strcmp(argv[2], "off"))
        return 2;
    const bool setting = moderation && argc == 3;
    unsigned register_value = 0;
    if (setting) {
        char* end;
        const auto value = strtoul(argv[2], &end, 0);
        if (!*argv[2] || *end || value > 0xffff)
            return 2;
        register_value = unsigned(value);
    }
    if (argc > 1 && !statistics && !moderation && !latency && !counters && !pressure) {
        fputs(
            "usage: nic-info [--stats | --counters | --rx-pressure [on|off] | --rx-latency | --moderation [RAW16]]\n",
            stderr);
        return 2;
    }
    // This inherited directory conveys connection rights only. No global name,
    // driver role, device grant or raw register access is acquired by this tool.
    const char* value = getenv("TUNIX_ETHERNET_FD");
    if (!value || !*value) {
        puts("nic-info: no inherited ethernet directory");
        return 1;
    }
    char* end;
    const auto scope = strtol(value, &end, 10);
    if (*end || scope < 0 || scope > 255) {
        return 1;
    }
    tunix_service_endpoint endpoint{};
    if (tunix_service_query(scope, &endpoint)) {
        perror("nic-info: query");
        return 1;
    }
    const int fd = tunix_service_connect(scope, "ethernet", 0);
    if (fd < 0) {
        perror("nic-info: connect");
        return 1;
    }
    ucred peer{};
    socklen_t size = sizeof(peer);
    const unsigned payload = latency                  ? 72
                             : (counters || pressure) ? 24
                             : moderation             ? 2
                             : statistics             ? 48
                                                      : 8;
    uint8_t message[raw_nic::header_size + 72];
    const auto operation = latency      ? raw_nic::rx_latency
                           : pressure   ? raw_nic::rx_pressure
                           : counters   ? raw_nic::counters
                           : moderation ? raw_nic::moderation
                           : statistics ? raw_nic::statistics
                                        : raw_nic::info;
    raw_nic::Header header{operation, endpoint.instance, 1, setting ? 2u : 0u, 0};
    if (pressure && argc == 3) {
        header.bytes = 1;
        message[raw_nic::header_size] = !strcmp(argv[2], "on");
    }
    if (setting)
        raw_nic::put(message + raw_nic::header_size, register_value, 2);
    raw_nic::encode(message, header);
    pollfd event{fd, POLLIN, 0};
    const bool sent = !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
                      peer.pid == endpoint.pid && peer.uid == tunix::accounts::core::nic &&
                      send(fd, message, raw_nic::header_size + header.bytes, MSG_NOSIGNAL) ==
                          ssize_t(raw_nic::header_size + header.bytes);
    const bool ready = sent && poll(&event, 1, 3000) == 1;
    const auto bytes = ready ? recv(fd, message, raw_nic::header_size + payload, MSG_TRUNC) : -1;
    close(fd);
    const bool envelope = bytes >= ssize_t(raw_nic::header_size) &&
                          raw_nic::decode(message, bytes, header) &&
                          header.operation == (operation | raw_nic::reply) &&
                          header.instance == endpoint.instance && header.sequence == 1;
    if (envelope && header.error) {
        errno = int(header.error);
        perror("nic-info");
        return 1;
    }
    if (!envelope || bytes != ssize_t(raw_nic::header_size + payload) || header.bytes != payload) {
        puts(setting ? "nic-info: configuration outcome unknown; query --moderation before retrying"
                     : "nic-info: unavailable or invalid service reply");
        return 1;
    }
    if (latency) {
        const auto* data = message + raw_nic::header_size;
        for (unsigned i = 0; i < 7; ++i)
            printf("RX-starved <%u us: %llu\n", 8u << (2 * i),
                   (unsigned long long)raw_nic::get(data + 8 * i, 8));
        printf("RX-starved >=32768 us: %llu max-ns=%llu\n",
               (unsigned long long)raw_nic::get(data + 56, 8),
               (unsigned long long)raw_nic::get(data + 64, 8));
        return 0;
    }
    if (pressure) {
        const auto* data = message + raw_nic::header_size;
        printf(
            "RX scans queued-without-credit=%llu full-without-credit=%llu full-with-credit=%llu\n",
            (unsigned long long)raw_nic::get(data, 8),
            (unsigned long long)raw_nic::get(data + 8, 8),
            (unsigned long long)raw_nic::get(data + 16, 8));
        return 0;
    }
    if (counters) {
        const auto* data = message + raw_nic::header_size;
        printf("MAC RX=%llu TX=%llu RX-errors=%u RX-missed=%u align-errors=%u\n",
               (unsigned long long)raw_nic::get(data, 8),
               (unsigned long long)raw_nic::get(data + 8, 8), unsigned(raw_nic::get(data + 16, 4)),
               unsigned(raw_nic::get(data + 20, 2)), unsigned(raw_nic::get(data + 22, 2)));
        return 0;
    }
    if (moderation) {
        printf("ethernet: RTL8168H moderation=0x%04x (raw register encoding)\n",
               unsigned(raw_nic::get(message + raw_nic::header_size, 2)));
        return 0;
    }
    if (statistics) {
        const auto* data = message + raw_nic::header_size;
        const auto link = unsigned(raw_nic::get(data + 4, 4));
        printf("ethernet: policy=%u carrier=%s speed=%u duplex=%s\n",
               unsigned(raw_nic::get(data, 4)),
               !(link & 1) ? "unknown"
               : link & 2  ? "up"
                           : "down",
               link >> 16,
               !(link & 1) ? "unknown"
               : link & 4  ? "full"
                           : "half");
        printf("TX-completed=%llu RX-delivered=%llu drops=%llu IRQ=%llu waits=%llu\n",
               (unsigned long long)raw_nic::get(data + 8, 8),
               (unsigned long long)raw_nic::get(data + 16, 8),
               (unsigned long long)raw_nic::get(data + 24, 8),
               (unsigned long long)raw_nic::get(data + 32, 8),
               (unsigned long long)raw_nic::get(data + 40, 8));
        return 0;
    }
    const auto* mac = message + raw_nic::header_size;
    printf("ethernet: %02x:%02x:%02x:%02x:%02x:%02x max-frame=%u\n", mac[0], mac[1], mac[2], mac[3],
           mac[4], mac[5], unsigned(raw_nic::get(mac + 6, 2)));
    return 0;
}
