#include "network_inventory.hpp"
#include <tunix/network_management.h>
#include <tunix/dns_text.hpp>
#include <netdb.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stddef.h>

namespace {
struct Option {
    const char* name;
    size_t offset;
    bool wide;
};

#define FIELD(name, wide) {#name, offsetof(tunix_dns_config, name), wide}
constexpr Option options[]{FIELD(timeout_ns, true),       FIELD(retry_ns, true),
                           FIELD(retry_cap_ns, true),     FIELD(backpressure_ns, true),
                           FIELD(rounds, false),          FIELD(udp_payload, false),
                           FIELD(aliases, false),         FIELD(addresses, false),
                           FIELD(targets, false),         FIELD(groups, false),
                           FIELD(waiters, false),         FIELD(jobs_per_turn, false),
                           FIELD(events_per_turn, false), FIELD(scan_steps, false),
                           FIELD(completions, false),     FIELD(stops, false),
                           FIELD(cache_entries, false),   FIELD(reclaim_steps, false),
                           FIELD(positive_ttl, false),    FIELD(negative_ttl, false),
                           FIELD(cache_bytes, true),      FIELD(ndots, false)};
#undef FIELD

bool option(tunix_dns_config& c, const char* name, const char* value) {
    if (!*value || *value == '-' || *value == '+')
        return false;
    char* end;
    errno = 0;
    const auto number = strtoull(value, &end, 10);
    if (errno || *end)
        return false;
    for (const auto& o : options)
        if (!strcmp(o.name, name)) {
            auto* field = reinterpret_cast<unsigned char*>(&c) + o.offset;
            if (o.wide)
                memcpy(field, &number, 8);
            else {
                if (number > UINT32_MAX)
                    return false;
                const uint32_t n = uint32_t(number);
                memcpy(field, &n, 4);
            }
            return true;
        }
    return false;
}

bool scope(int fd, tunix_dns_server& server, const char* device);

/** Parse a native DNS endpoint. IPv6 ports require brackets; dev bindings
 * resolve later through the retained management FD, never pathname state. */
bool server(int fd, tunix_dns_config6& config, const char* text) {
    auto& c = config.policy;
    if (c.count == 8 || strlen(text) >= 80)
        return false;
    char copy[80];
    strcpy(copy, text);
    char* address = copy;
    char* port_text = nullptr;
    if (*address == '[') {
        char* end = strchr(++address, ']');
        if (!end || (end[1] && end[1] != ':'))
            return false;
        if (end[1])
            port_text = end + 2;
        *end = 0;
    } else if (char* colon = strchr(address, ':'); colon && !strchr(colon + 1, ':')) {
        *colon = 0;
        port_text = colon + 1;
    }
    unsigned port = 53;
    if (port_text) {
        char* end;
        errno = 0;
        const auto n = strtoul(port_text, &end, 10);
        if (errno || !*port_text || *port_text == '-' || *port_text == '+' || *end || !n ||
            n > 65535)
            return false;
        port = unsigned(n);
    }
    char* zone = strchr(address, '%');
    if (zone) {
        *zone++ = 0;
        if (!*zone || strchr(zone, '%'))
            return false;
    }
    const auto at = c.count;
    in_addr ip{};
    c.servers[at] = {};
    if (inet_pton(AF_INET, address, &ip) == 1) {
        c.servers[at].address = ntohl(ip.s_addr);
        config.families[at] = AF_INET;
    } else if (inet_pton(AF_INET6, address, config.addresses6[at]) == 1) {
        config.families[at] = AF_INET6;
    } else
        return false;
    if (zone && (config.families[at] != AF_INET6 || !scope(fd, c.servers[at], zone)))
        return false;
    c.servers[at].port = uint16_t(port);
    ++c.count;
    return true;
}

char* word(char*& at) {
    while (*at == ' ' || *at == '\t' || *at == '\r')
        ++at;
    if (!*at || *at == '#')
        return nullptr;
    char* start = at;
    while (*at && *at != ' ' && *at != '\t' && *at != '\r' && *at != '#')
        ++at;
    if (*at == '#')
        *at = 0;
    else if (*at)
        *at++ = 0;
    return start;
}

bool domain(tunix_dns_config& c, const char* text, char* first, char*& rest, bool search = false) {
    if (c.domain_count == 16 || !text)
        return false;
    tunix_dns_domain d{};
    d.flags = search ? TUNIX_DNS_DOMAIN_SEARCH : 0;
    if (!tunix::dns::encode(text, d.name, d.name_bytes))
        return false;
    for (char* index = first; index; index = word(rest)) {
        if (index[0] < '0' || index[0] > '7' || index[1])
            return false;
        d.servers |= uint64_t(1) << unsigned(index[0] - '0');
    }
    c.domains[c.domain_count++] = d;
    return true;
}

bool scope(int fd, tunix_dns_server& s, const char* device) {
    tunix_net_message m{};
    m.version = TUNIX_NET_VERSION;
    m.size = sizeof(m);
    m.operation = TU_NET_SNAPSHOT;
    network_admin::Records links;
    if (!network_admin::inventory(fd, m, links, TU_NET_LINK))
        return false;
    uint64_t id = 0;
    bool numeric = *device != 0;
    for (const char* digit = device; *digit; ++digit) {
        if (*digit < '0' || *digit > '9' || id > (UINT64_MAX - unsigned(*digit - '0')) / 10) {
            numeric = false;
            break;
        }
        id = id * 10 + unsigned(*digit - '0');
    }
    for (const auto& link : links) {
        if (link.kind == TU_NET_LINK && ((numeric && id == link.interface_id) ||
                                         (!strncmp(link.name, device, sizeof(link.name)) &&
                                          strlen(device) < sizeof(link.name)))) {
            if (s.interface_id && s.interface_id != link.interface_id) {
                errno = EINVAL;
                return false;
            }
            s.interface_id = link.interface_id;
            s.attachment = link.attachment;
            return true;
        }
    }
    errno = ENODEV;
    return false;
}

/** Preflight the whole file into a snapshot; only one later management request
 * can mutate the provider. Unknown compatibility directives fail explicitly. */
bool load(int fd, tunix_dns_config6& config, const char* path, bool compatibility) {
    auto& c = config.policy;
    FILE* f = fopen(path, "r");
    if (!f)
        return false;
    c.count = c.domain_count = 0;
    memset(config.families, 0, sizeof(config.families));
    memset(config.addresses6, 0, sizeof(config.addresses6));
    memset(c.servers, 0, sizeof(c.servers));
    memset(c.domains, 0, sizeof(c.domains));
    char line[4096];
    size_t count = 0;
    unsigned n = 0;
    bool ok = true;
    for (;;) {
        const int byte = fgetc(f);
        if (byte != EOF && ++count > 65536) {
            ok = false;
            break;
        }
        if (byte == EOF || byte == '\n') {
            line[n] = 0;
            char* at = line;
            char* kind = word(at);
            if (kind) {
                char* key = word(at);
                char* value = word(at);
                if (!strcmp(kind, "nameserver")) {
                    ok = key && server(fd, config, key);
                    if (ok && value) {
                        char* device = word(at);
                        ok = !compatibility && !strcmp(value, "dev") && device && !word(at) &&
                             scope(fd, c.servers[c.count - 1], device);
                    }
                } else if (!compatibility && (!strcmp(kind, "route") || !strcmp(kind, "search")))
                    ok = domain(c, key, value, at, !strcmp(kind, "search"));
                else if (!compatibility && !strcmp(kind, "option"))
                    ok = key && value && !word(at) && option(c, key, value);
                else
                    ok = false;
            }
            n = 0;
            if (!ok || byte == EOF)
                break;
        } else {
            if (!byte || n + 1 == sizeof(line)) {
                ok = false;
                break;
            }
            line[n++] = char(byte);
        }
    }
    const int saved = ferror(f) ? (errno ? errno : EIO) : ok ? 0 : EINVAL;
    fclose(f);
    if (saved) {
        errno = saved;
        return false;
    }
    return true;
}

void address(uint32_t ip) {
    printf("%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}
}

int network_dns_main(int argc, char** argv) {
    const char* action = argc > 1 ? argv[1] : "show";
    const bool show = !strcmp(action, "show"), export_file = !strcmp(action, "export-resolv");
    const int fd = tunix_network_management_open(TUNIX_NET_INSPECT |
                                                 ((show || export_file) ? 0 : TUNIX_NET_CONFIGURE));
    if (fd < 0) {
        perror("ip dns: management");
        return 1;
    }
    tunix_net_message m{};
    m.version = TUNIX_NET_VERSION;
    m.size = sizeof(m);
    m.operation = TU_NET_RESOLVER6;
    m.resolver6.version = 2;
    m.resolver6.size = sizeof(m.resolver6);
    if (tunix_network_management(fd, &m)) {
        perror("ip dns: snapshot");
        close(fd);
        return 1;
    }
    auto& config = m.resolver6;
    auto& c = config.policy;
    int result = 0;
    if ((show || export_file) && argc <= 2) {
        if (export_file && c.domain_count) {
            fputs("ip dns: resolv.conf cannot represent domain routing\n", stderr);
            close(fd);
            return 1;
        }
        if (export_file)
            for (unsigned i = 0; i < c.count; ++i)
                if (c.servers[i].port != 53 || c.servers[i].interface_id) {
                    fputs("ip dns: resolv.conf cannot represent scoped/nonstandard-port policy\n",
                          stderr);
                    close(fd);
                    return 1;
                }
        if (show)
            printf("DNS generation %llu\n", (unsigned long long)c.generation);
        for (unsigned i = 0; i < c.count; ++i) {
            const auto& s = c.servers[i];
            printf("nameserver ");
            if (config.families[i] == AF_INET6) {
                char text[INET6_ADDRSTRLEN];
                if (!inet_ntop(AF_INET6, config.addresses6[i], text, sizeof(text))) {
                    close(fd);
                    return 1;
                }
                printf(show ? "[%s]" : "%s", text);
            } else
                address(s.address);
            if (show)
                printf(":%u interface=%llu attachment=%llu", s.port,
                       (unsigned long long)s.interface_id, (unsigned long long)s.attachment);
            putchar('\n');
        }
        if (show)
            for (unsigned i = 0; i < c.domain_count; ++i) {
                char text[NI_MAXHOST];
                const auto& r = c.domains[i];
                if (!tunix::dns::decode(r.name, r.name_bytes, text, sizeof(text))) {
                    close(fd);
                    return 1;
                }
                printf("%s %s", (r.flags & TUNIX_DNS_DOMAIN_SEARCH) ? "search" : "route", text);
                for (unsigned n = 0; n < c.count; ++n)
                    if (r.servers & (uint64_t(1) << n))
                        printf(" %u", n);
                putchar('\n');
            }
        if (show)
            for (const auto& o : options) {
                uint64_t number = 0;
                memcpy(&number, reinterpret_cast<const unsigned char*>(&c) + o.offset,
                       o.wide ? 8 : 4);
                printf("option %s %llu\n", o.name, (unsigned long long)number);
            }
    } else {
        bool ok = false;
        if ((!strcmp(action, "set") && argc >= 3) || (!strcmp(action, "clear") && argc == 2)) {
            c.count = c.domain_count = 0;
            memset(config.families, 0, sizeof(config.families));
            memset(config.addresses6, 0, sizeof(config.addresses6));
            memset(c.servers, 0, sizeof(c.servers));
            memset(c.domains, 0, sizeof(c.domains));
            ok = true;
            for (int i = 2; ok && i < argc; ++i)
                ok = server(fd, config, argv[i]);
        } else if ((!strcmp(action, "route") || !strcmp(action, "search")) && argc >= 3) {
            char indices[32]{};
            unsigned used = 0;
            ok = true;
            for (int i = 3; i < argc; ++i) {
                if (strlen(argv[i]) != 1 || used + 2 >= sizeof(indices)) {
                    ok = false;
                    break;
                }
                indices[used++] = argv[i][0];
                indices[used++] = ' ';
            }
            char* rest = indices;
            char* first = word(rest);
            if (ok)
                ok = domain(c, argv[2], first, rest, !strcmp(action, "search"));
        } else if (!strcmp(action, "bind") && argc == 5 && !strcmp(argv[3], "dev") &&
                   strlen(argv[2]) == 1 && argv[2][0] >= '0' && argv[2][0] <= '7' &&
                   unsigned(argv[2][0] - '0') < c.count) {
            ok = scope(fd, c.servers[unsigned(argv[2][0] - '0')], argv[4]);
        } else if (!strcmp(action, "routes-clear") && argc == 2) {
            c.domain_count = 0;
            memset(c.domains, 0, sizeof(c.domains));
            ok = true;
        } else if (!strcmp(action, "option") && argc == 4)
            ok = option(c, argv[2], argv[3]);
        else if ((!strcmp(action, "load") || !strcmp(action, "import-resolv")) && argc <= 3)
            ok = load(fd, config,
                      argc == 3                 ? argv[2]
                      : !strcmp(action, "load") ? "/etc/network/resolver.conf"
                                                : "/etc/resolv.conf",
                      !strcmp(action, "import-resolv"));
        if (!ok) {
            fputs("ip dns: invalid policy/command\n", stderr);
            result = 2;
        } else {
            c.operation = 1;
            if (tunix_network_management(fd, &m)) {
                perror("ip dns: replace");
                result = 1;
            }
        }
    }
    close(fd);
    return result || fflush(stdout) || ferror(stdout) ? (result ? result : 1) : 0;
}

int resolve_main(int argc, char** argv) {
    addrinfo hint{};
    hint.ai_socktype = SOCK_STREAM;
    bool reverse = false;
    const char* name = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-4"))
            hint.ai_family = AF_INET;
        else if (!strcmp(argv[i], "-6"))
            hint.ai_family = AF_INET6;
        else if (!strcmp(argv[i], "-r"))
            reverse = true;
        else if (!strcmp(argv[i], "--help")) {
            puts("usage: resolve [-4|-6] [-r] NAME|ADDRESS");
            return 0;
        } else if (name || argv[i][0] == '-')
            return 2;
        else
            name = argv[i];
    }
    if (!name)
        return 2;
    hint.ai_flags = AI_CANONNAME | (reverse ? AI_NUMERICHOST : 0);
    addrinfo* list = nullptr;
    int error = getaddrinfo(name, nullptr, &hint, &list);
    if (error) {
        if (error == EAI_SYSTEM)
            perror("resolve");
        else
            fprintf(stderr, "resolve: %s\n", gai_strerror(error));
        return 1;
    }
    for (auto* p = list; p; p = p->ai_next) {
        char host[NI_MAXHOST];
        error = getnameinfo(p->ai_addr, p->ai_addrlen, host, sizeof(host), nullptr, 0,
                            reverse ? NI_NAMEREQD : NI_NUMERICHOST);
        if (error)
            break;
        puts(host);
    }
    freeaddrinfo(list);
    if (error) {
        if (error == EAI_SYSTEM)
            perror("resolve");
        else
            fprintf(stderr, "resolve: %s\n", gai_strerror(error));
    }
    return error || fflush(stdout) || ferror(stdout) ? 1 : 0;
}
