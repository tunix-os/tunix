// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "network_inventory.hpp"
#include "network_replace.hpp"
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
using network::configuration::Buffer;

struct Policy {
    tunix_dns_options options{};
    uint64_t generation{};
    Buffer<tunix_dns_upstream> upstreams;
    Buffer<tunix_dns_suffix> routes;
    Buffer<uint32_t> members;
    Buffer<uint8_t> urls;

    void clear_routes() {
        routes.clear();
        members.clear();
    }

    void clear() {
        upstreams.clear();
        urls.clear();
        clear_routes();
    }

    bool replace(int fd) const {
        const tunix_dns_policy_header header{options, uint32_t(upstreams.count),
                                             uint32_t(routes.count), uint32_t(members.count),
                                             uint32_t(urls.count)};
        const size_t used = sizeof(header) + upstreams.count * sizeof(tunix_dns_upstream) +
                            routes.count * sizeof(tunix_dns_suffix) +
                            members.count * sizeof(uint32_t) + urls.count;
        Buffer<uint8_t> bytes;
        if (!bytes.reserve(used)) {
            errno = ENOMEM;
            return false;
        }
        auto pack = [&](const void* source, size_t size) {
            if (!size)
                return;
            memcpy(bytes.entries + bytes.count, source, size);
            bytes.count += size;
        };
        pack(&header, sizeof(header));
        pack(upstreams.entries, upstreams.count * sizeof(tunix_dns_upstream));
        pack(routes.entries, routes.count * sizeof(tunix_dns_suffix));
        pack(members.entries, members.count * sizeof(uint32_t));
        pack(urls.entries, urls.count);
        tunix_net_vector request{};
        request.version = TUNIX_NET_VERSION;
        request.size = sizeof(request);
        request.kind = TU_NET_VECTOR_DNS;
        request.generation = generation;
        return network_admin::replace(fd, request, bytes);
    }
};

template <class T, size_t N>
bool pages(int fd, unsigned kind, T (tunix_dns_dump::*data)[N], unsigned total, uint64_t generation,
           Buffer<T>& out) {
    if (!out.reserve(total)) {
        errno = ENOMEM;
        return false;
    }
    while (out.count < total) {
        tunix_net_message page{};
        page.version = TUNIX_NET_VERSION;
        page.size = sizeof(page);
        page.operation = TU_NET_RESOLVER_DUMP;
        page.generation = generation;
        page.cursor = out.count;
        page.resolver_dump.kind = kind;
        if (tunix_network_management(fd, &page))
            return false;
        const auto next = out.count + page.count;
        if (page.generation != generation || !page.count || page.count > N || next > total ||
            page.cursor != (next == total ? 0 : next)) {
            errno = EIO;
            return false;
        }
        const auto& records = page.resolver_dump.*data;
        for (unsigned i = 0; i < page.count; ++i)
            out.append(records[i]);
    }
    return true;
}

bool snapshot(int fd, Policy& out) {
    tunix_net_message page{};
    page.version = TUNIX_NET_VERSION;
    page.size = sizeof(page);
    page.operation = TU_NET_RESOLVER_DUMP;
    if (tunix_network_management(fd, &page))
        return false;
    const auto& header = page.resolver_dump.header;
    if (!page.generation || page.cursor || page.count ||
        header.options.dnssec > TU_DNSSEC_REQUIRE ||
        header.server_count > TUNIX_DNS_STATIC_SERVERS_MAX ||
        header.route_count > TUNIX_DNS_STATIC_ROUTES_MAX ||
        header.member_count > size_t(header.server_count) * header.route_count) {
        errno = EIO;
        return false;
    }
    Policy next;
    next.generation = page.generation;
    next.options = header.options;
    if (!pages(fd, TU_NET_DNS_UPSTREAMS, &tunix_dns_dump::upstreams, header.server_count,
               next.generation, next.upstreams) ||
        !pages(fd, TU_NET_DNS_SUFFIXES, &tunix_dns_dump::suffixes, header.route_count,
               next.generation, next.routes) ||
        !pages(fd, TU_NET_DNS_MEMBERS, &tunix_dns_dump::members, header.member_count,
               next.generation, next.members) ||
        !pages(fd, TU_NET_DNS_HTTPS, &tunix_dns_dump::https, header.https_bytes, next.generation,
               next.urls))
        return false;
    size_t at = 0;
    for (const auto& server : next.upstreams) {
        if (server.https_bytes > next.urls.count - at ||
            (server.https_bytes && next.urls[at + server.https_bytes - 1])) {
            errno = EIO;
            return false;
        }
        at += server.https_bytes;
    }
    if (at != next.urls.count) {
        errno = EIO;
        return false;
    }
    for (const auto& route : next.routes)
        if (route.first_member > next.members.count ||
            route.member_count > next.members.count - route.first_member) {
            errno = EIO;
            return false;
        }
    out = static_cast<Policy&&>(next);
    return true;
}

struct Option {
    const char* name;
    size_t offset;
    bool wide;
};

#define FIELD(name, wide) {#name, offsetof(tunix_dns_options, name), wide}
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

bool option(tunix_dns_options& c, const char* name, const char* value) {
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
bool server(int fd, Policy& config, const char* text, const char* url = nullptr) {
    // Printable IPv6 address, scope (decimal interface ID or interface name),
    // brackets, colon and a five-digit port.
    char copy[INET6_ADDRSTRLEN + 1 + 20 + 3 + 5];
    if (config.upstreams.count >= TUNIX_DNS_STATIC_SERVERS_MAX || strlen(text) >= sizeof(copy))
        return false;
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
    unsigned port = url ? 443 : 53;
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
    tunix_dns_upstream endpoint{};
    in_addr ip{};
    if (inet_pton(AF_INET, address, &ip) == 1) {
        endpoint.scope.address = ntohl(ip.s_addr);
        endpoint.family = AF_INET;
    } else if (inet_pton(AF_INET6, address, endpoint.address6) == 1) {
        endpoint.family = AF_INET6;
    } else
        return false;
    if (zone && (endpoint.family != AF_INET6 || !scope(fd, endpoint.scope, zone)))
        return false;
    endpoint.scope.port = uint16_t(port);
    if (url) {
        const size_t size = strlen(url) + 1;
        if (size > UINT32_MAX - config.urls.count || !config.urls.reserve(config.urls.count + size))
            return false;
        memcpy(config.urls.entries + config.urls.count, url, size);
        config.urls.count += size;
        endpoint.https_bytes = size;
    }
    return config.upstreams.append(endpoint);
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

bool server_index(const char* text, unsigned& value) {
    if (!text || *text < '0' || *text > '9')
        return false;
    char* end;
    errno = 0;
    const auto n = strtoul(text, &end, 10);
    if (errno || *end || n >= TUNIX_DNS_STATIC_SERVERS_MAX)
        return false;
    value = n;
    return true;
}

template <class Next> bool domain(Policy& config, const char* text, bool search, Next next) {
    if (config.routes.count >= TUNIX_DNS_STATIC_ROUTES_MAX || !text)
        return false;
    tunix_dns_suffix route{};
    route.flags = search ? TUNIX_DNS_DOMAIN_SEARCH : 0;
    if (!tunix::dns::encode(text, route.name, route.name_bytes))
        return false;
    bool selected[TUNIX_DNS_STATIC_SERVERS_MAX]{};
    while (const auto* argument = next()) {
        unsigned ordinal;
        if (!server_index(argument, ordinal))
            return false;
        selected[ordinal] = true;
    }
    route.first_member = config.members.count;
    for (unsigned i = 0; i < TUNIX_DNS_STATIC_SERVERS_MAX; ++i)
        if (selected[i] && !config.members.append(i))
            return false;
    route.member_count = config.members.count - route.first_member;
    return config.routes.append(route);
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

constexpr const char* modes[] = {"off", "validate", "require"};

bool dnssec(tunix_dns_options& config, const char* text) {
    for (unsigned mode = 0; mode <= TU_DNSSEC_REQUIRE; ++mode)
        if (!strcmp(text, modes[mode])) {
            config.dnssec = mode;
            return true;
        }
    return false;
}

/** Preflight the whole file into a snapshot; only one later management request
 * can mutate the provider. Unknown compatibility directives fail explicitly. */
bool load(int fd, Policy& config, const char* path, bool compatibility) {
    FILE* file = fopen(path, "r");
    if (!file)
        return false;
    config.clear();
    char* line = nullptr;
    size_t capacity = 0;
    bool ok = true;
    for (ssize_t length; ok && (length = getline(&line, &capacity, file)) >= 0;) {
        if (memchr(line, 0, size_t(length))) {
            ok = false;
            break;
        }
        if (length && line[length - 1] == '\n')
            line[length - 1] = 0;
        char* at = line;
        const auto* kind = word(at);
        if (!kind)
            continue;
        const auto* key = word(at);
        const auto* value = word(at);
        if (!strcmp(kind, "nameserver")) {
            ok = key && server(fd, config, key);
            if (ok && value) {
                const auto* device = word(at);
                ok = !compatibility && !strcmp(value, "dev") && device && !word(at) &&
                     scope(fd, config.upstreams[config.upstreams.count - 1].scope, device);
            }
        } else if (!compatibility && !strcmp(kind, "doh")) {
            ok = key && value && !word(at) && server(fd, config, key, value);
        } else if (!compatibility && !strcmp(kind, "dnssec")) {
            ok = key && !value && dnssec(config.options, key);
        } else if (!compatibility && (!strcmp(kind, "route") || !strcmp(kind, "search"))) {
            ok = domain(config, key, !strcmp(kind, "search"), [&] {
                const auto* current = value;
                value = word(at);
                return current;
            });
        } else if (!compatibility && !strcmp(kind, "option"))
            ok = key && value && !word(at) && option(config.options, key, value);
        else
            ok = false;
    }
    const int saved = !ok ? EINVAL : feof(file) ? 0 : (errno ? errno : EIO);
    free(line);
    fclose(file);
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
    Policy config;
    if (!snapshot(fd, config)) {
        perror("ip dns: snapshot");
        close(fd);
        return 1;
    }
    int result = 0;
    if ((show || export_file) && argc <= 2) {
        if (export_file && (config.routes.count || config.urls.count || config.options.dnssec)) {
            fputs("ip dns: resolv.conf cannot represent routing or protected DNS\n", stderr);
            close(fd);
            return 1;
        }
        if (export_file)
            for (const auto& server : config.upstreams)
                if (server.scope.port != 53 || server.scope.interface_id) {
                    fputs("ip dns: resolv.conf cannot represent scoped/nonstandard-port policy\n",
                          stderr);
                    close(fd);
                    return 1;
                }
        if (show)
            printf("DNS generation %llu\n", (unsigned long long)config.generation);
        if (show)
            printf("dnssec %s\n", modes[config.options.dnssec]);
        size_t url = 0;
        for (const auto& endpoint : config.upstreams) {
            const auto& s = endpoint.scope;
            fputs(endpoint.https_bytes ? "doh " : "nameserver ", stdout);
            if (endpoint.family == AF_INET6) {
                char text[INET6_ADDRSTRLEN];
                if (!inet_ntop(AF_INET6, endpoint.address6, text, sizeof(text))) {
                    close(fd);
                    return 1;
                }
                printf(show ? "[%s]" : "%s", text);
            } else
                address(s.address);
            if (show)
                printf(":%u interface=%llu attachment=%llu", s.port,
                       (unsigned long long)s.interface_id, (unsigned long long)s.attachment);
            if (endpoint.https_bytes) {
                printf(" %s", reinterpret_cast<const char*>(config.urls.entries + url));
                url += endpoint.https_bytes;
            }
            putchar('\n');
        }
        if (show)
            for (const auto& r : config.routes) {
                char text[NI_MAXHOST];
                if (!tunix::dns::decode(r.name, r.name_bytes, text, sizeof(text))) {
                    close(fd);
                    return 1;
                }
                printf("%s %s", (r.flags & TUNIX_DNS_DOMAIN_SEARCH) ? "search" : "route", text);
                for (unsigned n = 0; n < r.member_count; ++n)
                    printf(" %u", config.members[r.first_member + n]);
                putchar('\n');
            }
        if (show)
            for (const auto& o : options) {
                uint64_t number = 0;
                memcpy(&number, reinterpret_cast<const unsigned char*>(&config.options) + o.offset,
                       o.wide ? 8 : 4);
                printf("option %s %llu\n", o.name, (unsigned long long)number);
            }
    } else {
        bool ok = false;
        if ((!strcmp(action, "set") && argc >= 3) || (!strcmp(action, "clear") && argc == 2)) {
            config.clear();
            ok = true;
            for (int i = 2; ok && i < argc; ++i)
                ok = server(fd, config, argv[i]);
        } else if (!strcmp(action, "doh") && argc == 4) {
            config.clear();
            ok = server(fd, config, argv[2], argv[3]);
        } else if (!strcmp(action, "dnssec") && argc == 3) {
            ok = dnssec(config.options, argv[2]);
        } else if ((!strcmp(action, "route") || !strcmp(action, "search")) && argc >= 3) {
            int at = 3;
            ok = domain(config, argv[2], !strcmp(action, "search"),
                        [&]() -> const char* { return at < argc ? argv[at++] : nullptr; });
        } else if (!strcmp(action, "bind") && argc == 5 && !strcmp(argv[3], "dev")) {
            unsigned ordinal;
            ok = server_index(argv[2], ordinal) && ordinal < config.upstreams.count &&
                 scope(fd, config.upstreams[ordinal].scope, argv[4]);
        } else if (!strcmp(action, "routes-clear") && argc == 2) {
            config.clear_routes();
            ok = true;
        } else if (!strcmp(action, "option") && argc == 4) {
            ok = option(config.options, argv[2], argv[3]);
        } else if ((!strcmp(action, "load") || !strcmp(action, "import-resolv")) && argc <= 3)
            ok = load(fd, config,
                      argc == 3                 ? argv[2]
                      : !strcmp(action, "load") ? "/etc/network/resolver.conf"
                                                : "/etc/resolv.conf",
                      !strcmp(action, "import-resolv"));
        if (!ok) {
            fputs("ip dns: invalid policy/command\n", stderr);
            result = 2;
        } else if (!config.replace(fd)) {
            perror("ip dns: replace");
            result = 1;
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
