// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/network/configuration/interfaces.hpp"
#include <tunix/network_management.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include "network_ipv6_admin.hpp"

namespace {
using namespace network::configuration;
using network::internet::prefix_mask;

bool ip(const char* text, uint32_t& value) {
    return detail::ipv4({text, strlen(text)}, value);
}

bool prefix(const char* text, uint32_t& address, uint32_t& length) {
    if (!strcmp(text, "default")) {
        address = length = 0;
        return true;
    }
    const char* slash = strchr(text, '/');
    if (!slash || !detail::ipv4({text, size_t(slash - text)}, address))
        return false;
    unsigned n;
    if (!detail::number({slash + 1, strlen(slash + 1)}, 32, n))
        return false;
    length = n;
    return true;
}

void print_ip(uint32_t address) {
    printf("%u.%u.%u.%u", address >> 24, (address >> 16) & 255, (address >> 8) & 255,
           address & 255);
}

void erase(network_admin::Records& records, size_t index) {
    for (size_t i = index + 1; i < records.count; ++i)
        records[i - 1] = records[i];
    --records.count;
}

bool append(network_admin::Records& records, const tunix_net_record& record) {
    if (records.append(record))
        return true;
    errno = ENOMEM;
    return false;
}

bool connected(network_admin::Records& records, const tunix_net_record& address) {
    const auto network = address.address & prefix_mask(address.prefix);
    for (size_t i = 0; i < records.count; ++i) {
        const auto& route = records[i];
        if (route.kind == TU_NET_ROUTE && route.interface_id == address.interface_id &&
            !route.gateway && route.address == network && route.prefix == address.prefix)
            return true;
    }
    tunix_net_record route{};
    route.kind = TU_NET_ROUTE;
    route.interface_id = address.interface_id;
    route.attachment = address.attachment;
    route.address = network;
    route.prefix = address.prefix;
    return append(records, route);
}

void prune_routes(network_admin::Records& records, uint64_t id) {
    for (size_t i = 0; i < records.count;) {
        const auto route = records[i];
        if (route.kind != TU_NET_ROUTE || route.interface_id != id) {
            ++i;
            continue;
        }
        bool valid = false;
        for (size_t j = 0; j < records.count; ++j) {
            const auto& address = records[j];
            if (address.kind != TU_NET_ADDRESS || address.interface_id != id)
                continue;
            const auto mask = prefix_mask(address.prefix);
            valid |= route.gateway ? ((route.gateway & mask) == (address.address & mask))
                                   : (route.prefix >= address.prefix &&
                                      (route.address & mask) == (address.address & mask));
        }
        if (valid)
            ++i;
        else
            erase(records, i);
    }
}

bool read_policy(const char* path, Interfaces& policy) {
    Diagnostic error;
    if (!read_interfaces(path, policy, error)) {
        const int code = errno;
        if (error.error != Error::none)
            fprintf(stderr, "%s:%zu: invalid configuration (code %u)\n", path, error.line,
                    unsigned(error.error));
        errno = code;
        return false;
    }
    return true;
}

int commit(int fd, const tunix_net_message& snapshot, const network_admin::Records& records) {
    const tunix_net_vector request{TUNIX_NET_VERSION,
                                   sizeof(tunix_net_vector),
                                   TU_NET_VECTOR_IPV4,
                                   0,
                                   snapshot.provider,
                                   snapshot.generation,
                                   0,
                                   0,
                                   0,
                                   -1,
                                   0};
    if (network_admin::replace(fd, request, records))
        return 0;
    if (errno == EAGAIN)
        fputs("network: configuration changed; inspect and retry\n", stderr);
    else if (errno == EBUSY)
        fputs(
            "network: close sockets bound to the address before removing it or disabling its link\n",
            stderr);
    else
        perror("network: configuration not confirmed; inspect before retrying");
    return 1;
}

int dhcp_command(int argc, char** argv) {
    if (argc != 2)
        return 2;
    unsigned op;
    if (!strcmp(argv[0], "show"))
        op = TU_NET_DHCP4_SHOW;
    else if (!strcmp(argv[0], "renew"))
        op = TU_NET_DHCP4_RENEW;
    else if (!strcmp(argv[0], "release"))
        op = TU_NET_DHCP4_RELEASE;
    else
        return 2;
    const int fd = tunix_network_management_open(
        TUNIX_NET_INSPECT | (op == TU_NET_DHCP4_SHOW ? 0 : TUNIX_NET_CONFIGURE));
    if (fd < 0) {
        perror("ip dhcp");
        return 1;
    }
    tunix_net_message message{};
    message.version = TUNIX_NET_VERSION;
    message.size = sizeof(message);
    message.operation = TU_NET_SNAPSHOT;
    network_admin::Records links;
    if (!network_admin::inventory(fd, message, links, TU_NET_LINK)) {
        perror("ip dhcp: snapshot");
        close(fd);
        return 1;
    }
    const auto* target = network_admin::link(links, argv[1]);
    if (!target || target->interface_id <= 1) {
        fputs("ip dhcp: unknown physical interface\n", stderr);
        close(fd);
        return 1;
    }
    const auto id = target->interface_id, attachment = target->attachment;
    message = {};
    message.version = TUNIX_NET_VERSION;
    message.size = sizeof(message);
    message.operation = TU_NET_DHCP4;
    message.dhcp4.operation = op;
    message.dhcp4.interface_id = id;
    message.dhcp4.attachment = attachment;
    if (tunix_network_management(fd, &message)) {
        perror("ip dhcp");
        close(fd);
        return 1;
    }
    const auto& d = message.dhcp4;
    constexpr const char* states[]{"disabled",   "discovering", "requesting",  "probing",
                                   "publishing", "bound",       "renewing",    "rebinding",
                                   "declining",  "releasing",   "withdrawing", "cooling"};
    constexpr size_t page_size = sizeof(d.dns) / sizeof(d.dns[0]);
    if (d.state >= sizeof(states) / sizeof(states[0]) || d.dns_count > page_size) {
        close(fd);
        return 1;
    }
    Buffer<uint32_t> dns;
    for (unsigned i = 0; i < d.dns_count; ++i)
        if (!dns.append(d.dns[i])) {
            close(fd);
            return 1;
        }
    if (op == TU_NET_DHCP4_SHOW && d.dns_count == page_size) {
        uint64_t cursor = page_size;
        while (cursor) {
            tunix_net_message next{};
            next.version = TUNIX_NET_VERSION;
            next.size = sizeof(next);
            next.operation = TU_NET_DHCP4;
            next.generation = message.generation;
            next.cursor = cursor;
            next.dhcp4.interface_id = id;
            next.dhcp4.attachment = attachment;
            next.dhcp4.operation = TU_NET_DHCP4_SHOW_DNS;
            if (tunix_network_management(fd, &next)) {
                perror("ip dhcp: DNS page");
                close(fd);
                return 1;
            }
            if (next.dhcp4.dns_count > page_size ||
                (next.cursor &&
                 (next.dhcp4.dns_count != page_size || next.cursor != cursor + page_size))) {
                close(fd);
                return 1;
            }
            for (unsigned i = 0; i < next.dhcp4.dns_count; ++i)
                if (!dns.append(next.dhcp4.dns[i])) {
                    close(fd);
                    return 1;
                }
            cursor = next.cursor;
        }
    }
    close(fd);
    printf("%s: %s", argv[1], states[d.state]);
    if (d.address) {
        printf(" address ");
        print_ip(d.address);
        printf("/%u server ", d.prefix);
        print_ip(d.server);
        printf(" mtu %u expires_ns %llu", d.mtu, (unsigned long long)d.expires_at);
    }
    putchar('\n');
    for (auto address : dns) {
        printf("dns ");
        print_ip(address);
        putchar('\n');
    }
    return 0;
}

int interface_command(int argc, char** argv, bool up) {
    const char* path = "/etc/network/interfaces";
    const char* selected = nullptr;
    bool all = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-a") || !strcmp(argv[i], "--all"))
            all = true;
        else if (!strcmp(argv[i], "--interfaces") && i + 1 < argc)
            path = argv[++i];
        else if (!strcmp(argv[i], "--help")) {
            puts("usage: ifup|ifdown [--interfaces FILE] INTERFACE|-a");
            return 0;
        } else if (argv[i][0] == '-' || selected)
            return 2;
        else
            selected = argv[i];
    }
    if (all == bool(selected)) {
        fputs("network: select one interface or -a\n", stderr);
        return 2;
    }
    Interfaces policy;
    if (!read_policy(path, policy)) {
        perror("network: configuration");
        return 1;
    }
    const int fd = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    if (fd < 0) {
        perror("network: management");
        return 1;
    }
    tunix_net_message message{};
    message.version = 1;
    message.size = sizeof(message);
    message.operation = TU_NET_CONFIG_DUMP;
    network_admin::Records records;
    if (!network_admin::inventory(fd, message, records)) {
        perror("network: snapshot");
        close(fd);
        return 1;
    }
    bool found = false, okay = true;
    for (size_t n = 0; n < policy.count; ++n) {
        const auto& entry = policy.entries[n];
        if (all ? !entry.automatic : strcmp(entry.name, selected))
            continue;
        found = true;
        auto* target = network_admin::link(records, entry.name);
        if (!target) {
            fprintf(stderr, "network: configured interface %s is not admitted\n", entry.name);
            okay = false;
            break;
        }
        const auto identity = *target;
        target->flags = (target->flags & ~TUNIX_NET_UP) | (up ? TUNIX_NET_UP : 0);
        if (!up || entry.loopback || entry.ipv6)
            continue;
        target->flags = (target->flags & ~TUNIX_NET_DHCP) | (entry.dhcp ? TUNIX_NET_DHCP : 0);
        // Replace this interface's persistent policy as one generation, including
        // its default route. Unselected interfaces retain their exact records.
        for (size_t i = 0; i < records.count;)
            if (records[i].interface_id == identity.interface_id && records[i].kind != TU_NET_LINK)
                erase(records, i);
            else
                ++i;
        for (size_t i = 0; i < entry.address_count; ++i) {
            tunix_net_record address{};
            address.kind = TU_NET_ADDRESS;
            address.interface_id = identity.interface_id;
            address.attachment = identity.attachment;
            address.address = entry.addresses[i].address;
            address.prefix = entry.addresses[i].prefix;
            okay &= append(records, address) && connected(records, address);
        }
        if (entry.gateway) {
            tunix_net_record route{};
            route.kind = TU_NET_ROUTE;
            route.interface_id = identity.interface_id;
            route.attachment = identity.attachment;
            route.gateway = entry.gateway;
            okay &= append(records, route);
        }
        if (!okay)
            break;
    }
    if (!found && selected) {
        fputs("network: interface has no configuration stanza\n", stderr);
        okay = false;
    }
    int result = okay ? (found ? commit(fd, message, records) : 0) : 1;
    if (!result && up)
        for (size_t n = 0; n < policy.count; ++n) {
            const auto& entry = policy.entries[n];
            if (!entry.ipv6 || entry.loopback ||
                (all ? !entry.automatic : strcmp(entry.name, selected)))
                continue;
            const auto* target = network_admin::link(records, entry.name);
            if (!target ||
                !network_admin6::apply(fd, entry, target->interface_id, target->attachment)) {
                perror("network: IPv6 policy not confirmed; inspect before retrying");
                result = 1;
                break;
            }
        }
    close(fd);
    return result;
}
}

int network_dns_main(int, char**);

int network_admin_main(int argc, char** argv) {
    const char* executable = strrchr(argv[0], '/');
    executable = executable ? executable + 1 : argv[0];
    if (!strcmp(executable, "ifup") || !strcmp(executable, "ifdown"))
        return interface_command(argc, argv, !strcmp(executable, "ifup"));
    bool json = false, ipv6 = false;
    int at = 1;
    while (at < argc) {
        if (!strcmp(argv[at], "-j") || !strcmp(argv[at], "--json"))
            json = true;
        else if (!strcmp(argv[at], "-6"))
            ipv6 = true;
        else
            break;
        ++at;
    }
    if (ipv6 && at < argc && !strcmp(argv[at], "dns") && !json)
        return network_dns_main(argc - at, argv + at);
    if (ipv6 && at < argc && strcmp(argv[at], "--help"))
        return network_admin6::run(argc - at, argv + at, json);
    if (at == argc || !strcmp(argv[at], "--help")) {
        puts("usage: ip [-j] [-6] link|addr|route|neigh [show]");
        puts("       ip -6 addr|route show [dev INTERFACE]");
        puts("       ip -6 dhcp show|renew|release|auto|off|info|addresses INTERFACE");
        puts("       ip -6 dns show|set IPv6|[IPv6%INTERFACE_ID]:PORT...|clear");
        puts("       ip link set NAME up|down");
        puts("       ip addr add|del ADDRESS/PREFIX dev NAME");
        puts("       ip route add|del PREFIX|default [via GATEWAY] dev NAME [metric N]");
        puts("       ip neigh flush  (all admitted interfaces)");
        puts("       ip dhcp show|renew|release INTERFACE");
        puts("       ip dns show|set IPv4[:PORT]...|clear|option NAME VALUE|load [FILE]");
        puts("       ip dns doh ADDRESS[:PORT] https://HOST/PATH");
        puts("       ip dns dnssec off|validate|require");
        puts("       ip dns import-resolv [FILE]|export-resolv");
        puts("       ip dns route|search DOMAIN [SERVER_INDEX...]|routes-clear");
        puts("       ip dns bind SERVER_INDEX dev INTERFACE");
        return 0;
    }
    const char* object = argv[at++];
    if (!strcmp(object, "dns"))
        return json ? 2 : network_dns_main(argc - at + 1, argv + at - 1);
    if (!strcmp(object, "dhcp"))
        return json ? 2 : dhcp_command(argc - at, argv + at);
    const unsigned kind = !strcmp(object, "link")    ? TU_NET_LINK
                          : !strcmp(object, "addr")  ? TU_NET_ADDRESS
                          : !strcmp(object, "route") ? TU_NET_ROUTE
                          : !strcmp(object, "neigh") ? TU_NET_NEIGHBOR
                                                     : 0;
    if (!kind)
        return 2;
    const char* action = at < argc ? argv[at++] : "show";
    const bool show = !strcmp(action, "show");
    if (json && !show)
        return 2;
    const int fd =
        tunix_network_management_open(TUNIX_NET_INSPECT | (show ? 0 : TUNIX_NET_CONFIGURE));
    if (fd < 0) {
        perror("ip: management");
        return 1;
    }
    tunix_net_message message{};
    message.version = 1;
    message.size = sizeof(message);
    const bool flush = kind == TU_NET_NEIGHBOR && !strcmp(action, "flush") && at == argc;
    message.operation = show || flush ? TU_NET_SNAPSHOT : TU_NET_CONFIG_DUMP;
    network_admin::Records inventory;
    if (flush ? tunix_network_management(fd, &message)
              : !network_admin::inventory(fd, message, inventory,
                                          show && kind == TU_NET_NEIGHBOR ? TU_NET_LINK : 0)) {
        perror("ip: snapshot");
        close(fd);
        return 1;
    }
    if (show) {
        if (at != argc) {
            close(fd);
            return 2;
        }
        network_admin::Records neighbors;
        if (kind == TU_NET_NEIGHBOR) {
            message.operation = TU_NET_NEIGHBORS;
            message.count = 0;
            if (!network_admin::inventory(fd, message, neighbors)) {
                perror("ip: neighbors");
                close(fd);
                return 1;
            }
        }
        bool first = true;
        if (json)
            printf("{\"generation\":%llu,\"quiet_remaining_ns\":%llu,\"records\":[",
                   (unsigned long long)message.generation,
                   (unsigned long long)message.quiet_remaining_ns);
        for (const auto& record : kind == TU_NET_NEIGHBOR ? neighbors : inventory) {
            if (record.kind != kind)
                continue;
            if (json) {
                printf("%s{\"dev\":\"%.16s\",\"id\":%llu,\"flags\":%u,\"address\":\"",
                       first ? "" : ",", network_admin::name(inventory, record.interface_id),
                       (unsigned long long)record.interface_id, record.flags);
                print_ip(record.address);
                printf("\",\"prefix\":%u,\"gateway\":\"", record.prefix);
                print_ip(record.gateway);
                printf(
                    "\",\"metric\":%u,\"mtu\":%u,\"rx\":%llu,\"tx\":%llu,\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\"}",
                    record.metric, record.mtu, (unsigned long long)record.received,
                    (unsigned long long)record.transmitted, record.mac[0], record.mac[1],
                    record.mac[2], record.mac[3], record.mac[4], record.mac[5]);
            } else if (kind == TU_NET_LINK) {
                printf("%.16s: %s mtu %u mac %02x:%02x:%02x:%02x:%02x:%02x rx %llu tx %llu\n",
                       record.name, record.flags & TUNIX_NET_UP ? "UP" : "DOWN", record.mtu,
                       record.mac[0], record.mac[1], record.mac[2], record.mac[3], record.mac[4],
                       record.mac[5], (unsigned long long)record.received,
                       (unsigned long long)record.transmitted);
            } else {
                print_ip(record.address);
                if (kind != TU_NET_NEIGHBOR)
                    printf("/%u", record.prefix);
                if (record.gateway) {
                    printf(" via ");
                    print_ip(record.gateway);
                }
                printf(" dev %.16s", network_admin::name(inventory, record.interface_id));
                if (kind == TU_NET_ROUTE)
                    printf(" metric %u", record.metric);
                if (kind == TU_NET_NEIGHBOR)
                    printf(" state %u owner %u mac %02x:%02x:%02x:%02x:%02x:%02x", record.flags,
                           record.metric, record.mac[0], record.mac[1], record.mac[2],
                           record.mac[3], record.mac[4], record.mac[5]);
                if (kind != TU_NET_NEIGHBOR && (record.flags & TUNIX_NET_LEARNED))
                    printf(" dhcp");
                putchar('\n');
            }
            first = false;
        }
        if (json)
            puts("]}");
        else if (message.quiet_remaining_ns)
            printf("non-atomic IPv4 recovery quiet period: %llu ms remaining\n",
                   (unsigned long long)(message.quiet_remaining_ns / 1000000));
        close(fd);
        return fflush(stdout) || ferror(stdout) ? 1 : 0;
    }
    int result = 2;
    if (kind == TU_NET_LINK && !strcmp(action, "set") && at + 2 == argc) {
        auto* target = network_admin::link(inventory, argv[at]);
        if (target && (!strcmp(argv[at + 1], "up") || !strcmp(argv[at + 1], "down"))) {
            target->flags =
                (target->flags & ~TUNIX_NET_UP) | (!strcmp(argv[at + 1], "up") ? TUNIX_NET_UP : 0);
            result = commit(fd, message, inventory);
        }
    } else if (flush) {
        message.operation = TU_NET_FLUSH_NEIGHBORS;
        message.cursor = message.count = 0;
        result = tunix_network_management(fd, &message) ? 1 : 0;
    } else if ((kind == TU_NET_ADDRESS || kind == TU_NET_ROUTE) &&
               (!strcmp(action, "add") || !strcmp(action, "del")) && at < argc) {
        tunix_net_record record{};
        record.kind = kind;
        const char* device = nullptr;
        bool valid = prefix(argv[at++], record.address, record.prefix);
        while (valid && at < argc) {
            const char* option = argv[at++];
            if (at == argc) {
                valid = false;
                break;
            }
            if (!strcmp(option, "dev") && !device)
                device = argv[at++];
            else if (kind == TU_NET_ROUTE && !strcmp(option, "via") && !record.gateway)
                valid = ip(argv[at++], record.gateway);
            else if (kind == TU_NET_ROUTE && !strcmp(option, "metric")) {
                unsigned metric;
                valid = detail::number({argv[at], strlen(argv[at])}, UINT32_MAX, metric);
                ++at;
                record.metric = valid ? metric : 0;
            } else
                valid = false;
        }
        auto* target = device ? network_admin::link(inventory, device) : nullptr;
        if (valid && target && target->interface_id != 1) {
            record.interface_id = target->interface_id;
            record.attachment = target->attachment;
            bool changed = false;
            if (!strcmp(action, "add"))
                changed = append(inventory, record) &&
                          (kind != TU_NET_ADDRESS || connected(inventory, record));
            else
                for (size_t i = 0; i < inventory.count; ++i) {
                    const auto& old = inventory[i];
                    if (old.kind == record.kind && old.interface_id == record.interface_id &&
                        old.address == record.address && old.prefix == record.prefix &&
                        old.gateway == record.gateway && old.metric == record.metric) {
                        erase(inventory, i);
                        changed = true;
                        break;
                    }
                }
            if (changed) {
                if (kind == TU_NET_ADDRESS && !strcmp(action, "del"))
                    prune_routes(inventory, record.interface_id);
                result = commit(fd, message, inventory);
            } else {
                fputs("ip: record missing or configuration capacity exceeded\n", stderr);
                result = 1;
            }
        }
    }
    if (result == 2)
        fputs("ip: unsupported or invalid command; see --help\n", stderr);
    close(fd);
    return result;
}
