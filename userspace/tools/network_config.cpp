#include "../services/network/configuration/interfaces.hpp"
#include <stdio.h>
#include <string.h>

namespace {
using namespace network::configuration;

const char* error_name(Error error) {
    switch (error) {
    case Error::none:
        return "none";
    case Error::too_large:
        return "file exceeds 16 KiB";
    case Error::syntax:
        return "invalid syntax";
    case Error::unsupported:
        return "unsupported directive or method";
    case Error::duplicate:
        return "duplicate declaration";
    case Error::capacity:
        return "configuration quota exceeded";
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
    FILE* file = fopen(path, "r");
    if (!file) {
        perror("ifquery: open");
        return 1;
    }
    char input[16385];
    const auto bytes = fread(input, 1, sizeof(input), file);
    const bool failed = ferror(file);
    fclose(file);
    if (failed) {
        fputs("ifquery: configuration read failed\n", stderr);
        return 1;
    }
    Interfaces configuration{};
    Diagnostic diagnostic{};
    if (!parse_interfaces(input, bytes, configuration, diagnostic)) {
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
        // Names have already passed the strict ASCII interface-name grammar.
        if (list)
            puts(entry.name);
        else if (json) {
            printf("%s{\"name\":\"%s\",\"auto\":%s,\"method\":\"%s\",\"addresses\":[",
                   first ? "" : ",", entry.name, entry.automatic ? "true" : "false",
                   entry.loopback ? "loopback" : entry.dhcp ? "dhcp" : "static");
            for (unsigned n = 0; n < entry.address_count; ++n) {
                printf("%s\"", n ? "," : "");
                address(entry.addresses[n].address);
                printf("/%u\"", entry.addresses[n].prefix);
            }
            printf("],\"gateway\":");
            if (entry.gateway) {
                putchar('"');
                address(entry.gateway);
                putchar('"');
            } else
                printf("null");
            putchar('}');
        } else {
            if (entry.automatic)
                printf("auto %s\n", entry.name);
            printf("iface %s inet %s\n", entry.name,
                   entry.loopback ? "loopback" : entry.dhcp ? "dhcp" : "static");
            if (!entry.loopback) {
                for (unsigned n = 0; n < entry.address_count; ++n) {
                    printf("    address ");
                    address(entry.addresses[n].address);
                    printf("/%u\n", entry.addresses[n].prefix);
                }
                if (entry.gateway) {
                    printf("    gateway ");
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
