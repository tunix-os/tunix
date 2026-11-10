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
constexpr Option options[]{
    FIELD(timeout_ns, true),       FIELD(retry_ns, true),       FIELD(retry_cap_ns, true),
    FIELD(backpressure_ns, true),  FIELD(rounds, false),        FIELD(udp_payload, false),
    FIELD(aliases, false),         FIELD(addresses, false),     FIELD(targets, false),
    FIELD(groups, false),          FIELD(waiters, false),       FIELD(jobs_per_turn, false),
    FIELD(events_per_turn, false), FIELD(scan_steps, false),    FIELD(completions, false),
    FIELD(stops, false),           FIELD(cache_entries, false), FIELD(reclaim_steps, false),
    FIELD(positive_ttl, false),    FIELD(negative_ttl, false),  FIELD(cache_bytes, true)};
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

bool server(tunix_dns_config& c, const char* text) {
    if (c.count == 8 || strlen(text) >= 64)
        return false;
    char copy[64];
    strcpy(copy, text);
    unsigned port = 53;
    if (char* colon = strchr(copy, ':')) {
        *colon++ = 0;
        char* end;
        errno = 0;
        const auto n = strtoul(colon, &end, 10);
        if (errno || !*colon || *end || !n || n > 65535)
            return false;
        port = unsigned(n);
    }
    in_addr ip{};
    if (inet_pton(AF_INET, copy, &ip) != 1)
        return false;
    c.servers[c.count++] = {ntohl(ip.s_addr), uint16_t(port), 0, 0, 0};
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

/** Preflight the whole file into a snapshot; only one later management request
 * can mutate the provider. Unknown compatibility directives fail explicitly. */
bool load(tunix_dns_config& c, const char* path, bool compatibility) {
    FILE* f = fopen(path, "r");
    if (!f)
        return false;
    c.count = 0;
    memset(c.servers, 0, sizeof(c.servers));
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
                if (!strcmp(kind, "nameserver"))
                    ok = key && !value && server(c, key);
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
    m.operation = TU_NET_RESOLVER;
    if (tunix_network_management(fd, &m)) {
        perror("ip dns: snapshot");
        close(fd);
        return 1;
    }
    auto& c = m.resolver;
    int result = 0;
    if ((show || export_file) && argc <= 2) {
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
            address(s.address);
            if (show)
                printf(":%u interface=%llu attachment=%llu", s.port,
                       (unsigned long long)s.interface_id, (unsigned long long)s.attachment);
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
            c.count = 0;
            memset(c.servers, 0, sizeof(c.servers));
            ok = true;
            for (int i = 2; ok && i < argc; ++i)
                ok = server(c, argv[i]);
        } else if (!strcmp(action, "option") && argc == 4)
            ok = option(c, argv[2], argv[3]);
        else if ((!strcmp(action, "load") || !strcmp(action, "import-resolv")) && argc <= 3)
            ok = load(c,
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
