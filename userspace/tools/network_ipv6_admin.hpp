// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "network_inventory.hpp"
#include "network_replace.hpp"
#include <tunix/network_management.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

namespace network_admin6 {
inline bool number(const char* text, unsigned limit, uint32_t& value) {
    if (!*text)
        return false;
    uint32_t out = 0;
    while (*text) {
        const unsigned digit = unsigned(*text++ - '0');
        if (digit > 9 || out > (limit - digit) / 10)
            return false;
        out = out * 10 + digit;
    }
    value = out;
    return true;
}

inline bool cidr(const char* text, uint8_t (&address)[16], uint32_t& prefix) {
    if (!strcmp(text, "default")) {
        memset(address, 0, 16);
        prefix = 0;
        return true;
    }
    const auto* slash = strchr(text, '/');
    if (!slash || slash == text || size_t(slash - text) >= INET6_ADDRSTRLEN)
        return false;
    char bytes[INET6_ADDRSTRLEN]{};
    memcpy(bytes, text, slash - text);
    return inet_pton(AF_INET6, bytes, address) == 1 && number(slash + 1, 128, prefix);
}

/** JSON inspection uses the additive dual-family snapshot. Ordinary DNS
 * commands, including file loading, share network_dns_main's single parser. */
inline int dns(int argc, char** argv, bool json) {
    if (!json || argc > 1 || (argc && strcmp(argv[0], "show")))
        return 2;
    const int fd = tunix_network_management_open(TUNIX_NET_INSPECT);
    if (fd < 0) {
        perror("ip -6 dns: management");
        return 1;
    }
    tunix_net_message message{};
    message.version = TUNIX_NET_VERSION;
    message.size = sizeof(message);
    message.operation = TU_NET_RESOLVER6;
    message.resolver6.version = 2;
    message.resolver6.size = sizeof(message.resolver6);
    if (tunix_network_management(fd, &message)) {
        perror("ip -6 dns: snapshot");
        close(fd);
        return 1;
    }
    const auto& six = message.resolver6;
    const auto& config = six.policy;
    printf("{\"generation\":%llu,\"servers\":[", (unsigned long long)config.generation);
    for (unsigned i = 0; i < config.count; ++i) {
        char text[INET6_ADDRSTRLEN];
        const auto& server = config.servers[i];
        if (six.families[i] == AF_INET6)
            inet_ntop(AF_INET6, six.addresses6[i], text, sizeof(text));
        else {
            const uint32_t address = htonl(server.address);
            inet_ntop(AF_INET, &address, text, sizeof(text));
        }
        printf("%s{\"address\":\"%s\",\"family\":%u,\"port\":%u,\"interface\":%llu}", i ? "," : "",
               text, six.families[i], server.port, (unsigned long long)server.interface_id);
    }
    puts("]}");
    close(fd);
    return fflush(stdout) || ferror(stdout) ? 1 : 0;
}

/** ifup applies a preflighted per-link IPv6 set in one provider transaction.
 * The caller has already resolved the name against admitted link inventory. */
template <class Interface>
inline bool apply(int fd, const Interface& policy, uint64_t interface, uint64_t attachment) {
    tunix_net_message message{};
    message.version = TUNIX_NET_VERSION;
    message.size = sizeof(message);
    message.operation = TU_NET_IPV6;
    message.ipv6.interface_id = interface;
    message.ipv6.attachment = attachment;
    if (tunix_network_management(fd, &message))
        return false;
    const unsigned mode = policy.dhcp           ? TU_NET_DHCP6_ADDRESSES
                          : policy.information6 ? TU_NET_DHCP6_INFORMATION
                          : policy.autoconf6    ? TU_NET_DHCP6_AUTO
                                                : TU_NET_DHCP6_DISABLED;
    network::configuration::Buffer<tunix_net_ipv6_record> records;
    auto append = [&](unsigned kind, const uint8_t* address, unsigned prefix) {
        tunix_net_ipv6_record record{};
        record.kind = kind;
        record.interface_id = interface;
        record.attachment = attachment;
        record.prefix = prefix;
        memcpy(kind == TU_NET_ADDRESS ? record.address : record.gateway, address, 16);
        if (records.append(record))
            return true;
        errno = ENOMEM;
        return false;
    };
    for (size_t i = 0; i < policy.address6_count; ++i)
        if (!append(TU_NET_ADDRESS, policy.addresses6[i].address.bytes,
                    policy.addresses6[i].prefix))
            return false;
    if (!policy.gateway6.unspecified() && !append(TU_NET_ROUTE, policy.gateway6.bytes, 0))
        return false;
    const tunix_net_vector request{TUNIX_NET_VERSION,
                                   sizeof(tunix_net_vector),
                                   TU_NET_VECTOR_IPV6,
                                   mode,
                                   message.provider,
                                   message.generation,
                                   interface,
                                   attachment,
                                   0,
                                   -1,
                                   0};
    return network_admin::replace(fd, request, records);
}

/** Native IPv6 command path; inspection and mutation use the same attenuated
 * management FD and exact provider/attachment identities as IPv4 tools. */
inline int run(int argc, char** argv, bool json) {
    if (!argc)
        return 2;
    if (!strcmp(argv[0], "dns"))
        return dns(argc - 1, argv + 1, json);
    const bool dhcp = !strcmp(argv[0], "dhcp");
    const unsigned kind = !strcmp(argv[0], "addr")    ? TU_NET_ADDRESS
                          : !strcmp(argv[0], "route") ? TU_NET_ROUTE
                                                      : 0;
    if (!dhcp && !kind)
        return 2;
    const char* action = argc > 1 ? argv[1] : "show";
    const bool show = !strcmp(action, "show");
    if (json && (!show || dhcp))
        return 2;
    const char* device = nullptr;
    tunix_net_ipv6_record edit{};
    unsigned operation = TU_NET_IPV6_SHOW, mode = 0;
    if (dhcp) {
        if (argc != 3)
            return 2;
        device = argv[2];
        if (!strcmp(action, "renew"))
            operation = TU_NET_IPV6_DHCP_RENEW;
        else if (!strcmp(action, "release"))
            operation = TU_NET_IPV6_DHCP_RELEASE;
        else if (!show) {
            operation = TU_NET_IPV6_DHCP_MODE;
            if (!strcmp(action, "auto"))
                mode = TU_NET_DHCP6_AUTO;
            else if (!strcmp(action, "off"))
                mode = TU_NET_DHCP6_DISABLED;
            else if (!strcmp(action, "info"))
                mode = TU_NET_DHCP6_INFORMATION;
            else if (!strcmp(action, "addresses"))
                mode = TU_NET_DHCP6_ADDRESSES;
            else
                return 2;
        }
    } else if (show) {
        if (argc != 1 && argc != 2 && (argc != 4 || strcmp(argv[2], "dev")))
            return 2;
        if (argc == 4)
            device = argv[3];
    } else {
        const bool add = !strcmp(action, "add"), remove = !strcmp(action, "del");
        if ((!add && !remove) || argc < 5 || !cidr(argv[2], edit.address, edit.prefix))
            return 2;
        edit.kind = kind;
        operation = kind == TU_NET_ADDRESS
                        ? (add ? TU_NET_IPV6_ADDRESS_ADD : TU_NET_IPV6_ADDRESS_DELETE)
                        : (add ? TU_NET_IPV6_ROUTE_ADD : TU_NET_IPV6_ROUTE_DELETE);
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "dev") && i + 1 < argc && !device)
                device = argv[++i];
            else if (kind == TU_NET_ROUTE && !strcmp(argv[i], "via") && i + 1 < argc) {
                if (inet_pton(AF_INET6, argv[++i], edit.gateway) != 1)
                    return 2;
            } else if (kind == TU_NET_ROUTE && !strcmp(argv[i], "metric") && i + 1 < argc) {
                if (!number(argv[++i], UINT32_MAX, edit.metric))
                    return 2;
            } else
                return 2;
        }
        if (!device)
            return 2;
    }
    const int fd =
        tunix_network_management_open(TUNIX_NET_INSPECT | (show ? 0 : TUNIX_NET_CONFIGURE));
    if (fd < 0) {
        perror("ip -6: management");
        return 1;
    }
    tunix_net_message inventory{};
    inventory.version = TUNIX_NET_VERSION;
    inventory.size = sizeof(inventory);
    inventory.operation = TU_NET_SNAPSHOT;
    network_admin::Records links;
    if (!network_admin::inventory(fd, inventory, links, TU_NET_LINK)) {
        perror("ip -6: links");
        close(fd);
        return 1;
    }
    const auto* selected = device ? network_admin::link(links, device) : nullptr;
    if (device && (!selected || (selected->interface_id == 1 && (!show || dhcp)))) {
        errno = ENODEV;
        perror("ip -6: interface");
        close(fd);
        return 1;
    }
    tunix_net_message query{};
    query.version = TUNIX_NET_VERSION;
    query.size = sizeof(query);
    query.operation = TU_NET_IPV6;
    if (selected) {
        query.ipv6.interface_id = selected->interface_id;
        query.ipv6.attachment = selected->attachment;
    }
    if (tunix_network_management(fd, &query)) {
        perror("ip -6: snapshot");
        close(fd);
        return 1;
    }
    if (!show) {
        query.cursor = 0;
        query.ipv6.operation = operation;
        query.ipv6.mode = mode;
        query.ipv6.count = operation <= TU_NET_IPV6_ROUTE_DELETE ? 1 : 0;
        if (query.ipv6.count) {
            edit.interface_id = selected->interface_id;
            edit.attachment = selected->attachment;
            query.ipv6.records[0] = edit;
        }
        const int result = tunix_network_management(fd, &query);
        if (result)
            perror("ip -6: change not confirmed; inspect before retrying");
        close(fd);
        return result ? 1 : 0;
    }
    if (dhcp) {
        printf("%s dhcp6 mode=%u state=%u renew_ns=%llu rebind_ns=%llu\n", device, query.ipv6.mode,
               query.ipv6.state, (unsigned long long)query.ipv6.renew_at,
               (unsigned long long)query.ipv6.rebind_at);
        close(fd);
        return 0;
    }
    bool first = true;
    if (json)
        printf("{\"generation\":%llu,\"records\":[", (unsigned long long)query.generation);
    for (;;) {
        for (unsigned i = 0; i < query.ipv6.count; ++i) {
            const auto& record = query.ipv6.records[i];
            if (record.kind != kind)
                continue;
            char address[INET6_ADDRSTRLEN], gateway[INET6_ADDRSTRLEN];
            inet_ntop(AF_INET6, record.address, address, sizeof(address));
            inet_ntop(AF_INET6, record.gateway, gateway, sizeof(gateway));
            const auto* name = network_admin::name(links, record.interface_id);
            if (json)
                printf(
                    "%s{\"interface\":\"%s\",\"address\":\"%s\",\"prefix\":%u,\"gateway\":\"%s\",\"flags\":%u,\"valid_until_ns\":%llu}",
                    first ? "" : ",", name, address, record.prefix, gateway, record.flags,
                    (unsigned long long)record.valid_until);
            else if (kind == TU_NET_ADDRESS)
                printf("inet6 %s/%u dev %s state=%u origin=%u\n", address, record.prefix, name,
                       record.flags & 255, record.flags >> 8);
            else
                printf("%s/%u via %s dev %s metric %u%s\n", address, record.prefix, gateway, name,
                       record.metric, record.flags & TUNIX_NET_LEARNED ? " learned" : "");
            first = false;
        }
        if (!query.cursor)
            break;
        if (tunix_network_management(fd, &query)) {
            perror("ip -6: page");
            close(fd);
            return 1;
        }
    }
    if (json)
        puts("]}");
    close(fd);
    return 0;
}
}
