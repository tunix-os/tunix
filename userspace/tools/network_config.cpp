// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/network/configuration/interfaces.hpp"
#include <stdio.h>
#include <arpa/inet.h>
#include <string.h>

namespace {
using namespace network::configuration;

const char* error_name(Error error) {
    switch (error) {
    case Error::none:
        return "none";
    case Error::memory:
        return "out of memory";
    case Error::syntax:
        return "invalid syntax";
    case Error::unsupported:
        return "unsupported directive or method";
    case Error::duplicate:
        return "duplicate declaration";
    case Error::address:
        return "invalid address or prefix";
    case Error::incomplete:
        return "incomplete or inconsistent configuration";
    }
    return "invalid configuration";
}

void address(uint32_t value) {
    printf("%u.%u.%u.%u", value >> 24, (value >> 16) & 255, (value >> 8) & 255, value & 255);
}

void address(network::ipv6::Address value) {
    char text[INET6_ADDRSTRLEN];
    if (inet_ntop(AF_INET6, value.bytes, text, sizeof(text)))
        fputs(text, stdout);
}

}

/** Persistent-policy inspection only. Never opens a network-management handle
 * or claims the displayed addresses are currently active. Parse the entire file
 * first, so even a filtered query cannot hide an error in another stanza. */
int network_config_main(int argc, char** argv) {
    const char* path = "/etc/network/interfaces";
    const char* selected = nullptr;
    bool json = false, list = false, automatic = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--json"))
            json = true;
        else if (!strcmp(argv[i], "--list"))
            list = true;
        else if (!strcmp(argv[i], "--auto"))
            automatic = true;
        else if (!strcmp(argv[i], "--interfaces") && i + 1 < argc)
            path = argv[++i];
        else if (!strcmp(argv[i], "--help")) {
            puts("usage: ifquery [--interfaces FILE] [--json | --list] [--auto] [INTERFACE]");
            puts("Show persistent configuration, not live interface state.");
            return 0;
        } else if (argv[i][0] == '-' || selected) {
            fputs("ifquery: invalid arguments; see --help\n", stderr);
            return 2;
        } else
            selected = argv[i];
    }
    if (json && list) {
        fputs("ifquery: --json and --list are mutually exclusive\n", stderr);
        return 2;
    }
    Interfaces configuration;
    Diagnostic diagnostic;
    if (!read_interfaces(path, configuration, diagnostic)) {
        if (diagnostic.error == Error::none)
            perror(path);
        else
            fprintf(stderr, "ifquery: %s:%zu: %s\n", path, diagnostic.line,
                    error_name(diagnostic.error));
        return 1;
    }
    if (selected) {
        bool found = false;
        for (size_t i = 0; i < configuration.count; ++i)
            if (!strcmp(configuration.entries[i].name, selected))
                found = true;
        if (!found) {
            fprintf(stderr, "ifquery: unknown interface %s\n", selected);
            return 1;
        }
    }
    if (json)
        printf("{\"source\":\"persistent\",\"interfaces\":[");
    bool first = true;
    for (size_t i = 0; i < configuration.count; ++i) {
        const auto& entry = configuration.entries[i];
        if ((selected && strcmp(selected, entry.name)) || (automatic && !entry.automatic))
            continue;
        bool prior_auto = false;
        for (size_t n = 0; n < i; ++n)
            prior_auto |= configuration.entries[n].automatic &&
                          !strcmp(configuration.entries[n].name, entry.name);
        // Names have already passed the strict ASCII interface-name grammar.
        if (list) {
            if (!prior_auto)
                puts(entry.name);
        } else if (json) {
            printf(
                "%s{\"name\":\"%s\",\"family\":\"%s\",\"auto\":%s,\"method\":\"%s\",\"addresses\":[",
                first ? "" : ",", entry.name, entry.ipv6 ? "inet6" : "inet",
                entry.automatic ? "true" : "false",
                entry.loopback       ? "loopback"
                : entry.dhcp         ? "dhcp"
                : entry.autoconf6    ? "auto"
                : entry.information6 ? "dhcp-info"
                                     : "static");
            for (size_t n = 0; n < (entry.ipv6 ? entry.address6_count : entry.address_count); ++n) {
                printf("%s\"", n ? "," : "");
                if (entry.ipv6)
                    address(entry.addresses6[n].address);
                else
                    address(entry.addresses[n].address);
                printf("/%u\"",
                       entry.ipv6 ? entry.addresses6[n].prefix : entry.addresses[n].prefix);
            }
            printf("],\"gateway\":");
            if (entry.gateway || !entry.gateway6.unspecified()) {
                putchar('"');
                if (entry.ipv6)
                    address(entry.gateway6);
                else
                    address(entry.gateway);
                putchar('"');
            } else
                printf("null");
            putchar('}');
        } else {
            if (entry.automatic && !prior_auto)
                printf("auto %s\n", entry.name);
            printf("iface %s %s %s\n", entry.name, entry.ipv6 ? "inet6" : "inet",
                   entry.loopback       ? "loopback"
                   : entry.dhcp         ? "dhcp"
                   : entry.autoconf6    ? "auto"
                   : entry.information6 ? "dhcp-info"
                                        : "static");
            if (!entry.loopback) {
                for (size_t n = 0; n < (entry.ipv6 ? entry.address6_count : entry.address_count);
                     ++n) {
                    printf("    address ");
                    if (entry.ipv6)
                        address(entry.addresses6[n].address);
                    else
                        address(entry.addresses[n].address);
                    printf("/%u\n",
                           entry.ipv6 ? entry.addresses6[n].prefix : entry.addresses[n].prefix);
                }
                if (entry.gateway || !entry.gateway6.unspecified()) {
                    printf("    gateway ");
                    if (entry.ipv6)
                        address(entry.gateway6);
                    else
                        address(entry.gateway);
                    putchar('\n');
                }
            }
        }
        first = false;
    }
    if (json)
        puts("]}");
    return fflush(stdout) || ferror(stdout) ? 1 : 0;
}

#ifdef NETWORK_CONFIG_HOST_TEST
int main(int argc, char** argv) {
    return network_config_main(argc, argv);
}
#endif
