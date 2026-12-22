// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <netdb.h>
#include <tunix/resolver.h>
#include <tunix/network_context.h>
#include <tunix/dns_text.hpp>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
const char *hosts = "", *services = "";

struct File {
    const char* text{};
    size_t at{};
    bool used{};
} files[8];

struct Wire {
    tunix_resolve_result reply{};
    tunix_resolve_addresses_result addresses{};
    tunix_resolve_address_page page{};
    tunix_resolve_target_page targets{};
    bool paged{}, target_pages{}, coupled{}, used{};
} wires[8];

unsigned queries{}, opens{}, last_flags{};
unsigned families{};
bool provider = true;
unsigned a_status{}, aaaa_status{}, ptr_status{}, aaaa_kind = TU_RESOLVE_POSITIVE;
unsigned a_count = 1, aaaa_count = 1;
bool bad_second_page{};
char last_question[NI_MAXHOST];
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            printf("netdb lookup: failure at %d\n", __LINE__);                                     \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

void reset() {
    for (const auto& f : files)
        CHECK(!f.used);
    for (const auto& w : wires)
        CHECK(!w.used);
    hosts = services = "";
    queries = opens = 0;
    families = 0;
    provider = true;
    a_status = aaaa_status = ptr_status = 0;
    aaaa_kind = TU_RESOLVE_POSITIVE;
    a_count = aaaa_count = 1;
    bad_second_page = false;
}

unsigned length(addrinfo* p) {
    unsigned n = 0;
    for (; p; p = p->ai_next)
        ++n;
    return n;
}
}

extern "C" int tunix_network_families() {
    return families;
}

extern "C" int open(const char* path, int, ...) {
    ++opens;
    const char* data = !strcmp(path, "/etc/hosts")      ? hosts
                       : !strcmp(path, "/etc/services") ? services
                                                        : nullptr;
    if (!data) {
        errno = ENOENT;
        return -1;
    }
    for (unsigned i = 0; i < 8; ++i)
        if (!files[i].used) {
            files[i] = {data, 0, true};
            return int(10 + i);
        }
    abort();
}

extern "C" int close(int fd) {
    if (fd >= 100 && fd < 108) {
        CHECK(wires[fd - 100].used);
        wires[fd - 100].used = false;
        return 0;
    }
    CHECK(fd >= 10 && fd < 18 && files[fd - 10].used);
    files[fd - 10].used = false;
    return 0;
}

extern "C" ssize_t read(int fd, void* out, size_t count) {
    if (fd >= 100 && fd < 108) {
        auto& w = wires[fd - 100];
        if (w.target_pages) {
            CHECK(w.used && count >= sizeof(w.targets));
            memcpy(out, &w.targets, sizeof(w.targets));
            return sizeof(w.targets);
        }
        if (w.paged) {
            auto page = w.page;
            CHECK(w.used && count >= sizeof(page));
            const auto left = page.total - page.offset;
            page.count = left < TUNIX_RESOLVE_PAGE_ADDRESSES ? left : TUNIX_RESOLVE_PAGE_ADDRESSES;
            for (unsigned i = 0; i < page.count; ++i) {
                const auto index = page.offset + i;
                const bool ipv6 = index < page.ipv6_total;
                CHECK(inet_pton(ipv6 ? AF_INET6 : AF_INET, ipv6 ? "2001:db8::42" : "192.0.2.42",
                                page.addresses[i]) == 1);
                page.addresses[i][ipv6 ? 15 : 3] = uint8_t(42 + index);
            }
            if (bad_second_page && page.offset)
                ++page.offset;
            w.page.offset += page.count;
            memcpy(out, &page, sizeof(page));
            return sizeof(page);
        }
        const auto size = w.coupled ? sizeof(w.addresses) : sizeof(w.reply);
        CHECK(w.used && count >= size);
        memcpy(out,
               w.coupled ? static_cast<const void*>(&w.addresses)
                         : static_cast<const void*>(&w.reply),
               size);
        return ssize_t(size);
    }
    CHECK(fd >= 10 && fd < 18 && files[fd - 10].used);
    auto& f = files[fd - 10];
    size_t n = strlen(f.text + f.at);
    if (n > count)
        n = count;
    memcpy(out, f.text + f.at, n);
    f.at += n;
    return ssize_t(n);
}

extern "C" int tunix_resolve_start(const tunix_resolve_query* q) {
    ++queries;
    last_flags = q->flags;
    CHECK(tunix::dns::decode(q->name, q->name_bytes, last_question, sizeof(last_question)));
    if (!provider) {
        errno = ENETUNREACH;
        return -1;
    }
    for (unsigned i = 0; i < 8; ++i)
        if (!wires[i].used) {
            wires[i] = {};
            wires[i].used = true;
            if (q->type == TU_RESOLVE_PTR && (q->flags & TUNIX_RESOLVE_PAGED)) {
                wires[i].target_pages = true;
                auto& page = wires[i].targets;
                page.version = TUNIX_RESOLVE_VERSION;
                page.size = sizeof(page);
                page.status = ptr_status;
                if (!page.status) {
                    page.kind = TU_RESOLVE_POSITIVE;
                    page.total = 19;
                    page.count = TUNIX_RESOLVE_TARGETS;
                    uint32_t bytes;
                    CHECK(tunix::dns::encode("reverse.example", page.targets[0], bytes));
                    page.targets_bytes[0] = uint16_t(bytes);
                }
                return int(100 + i);
            }
            if (q->flags & TUNIX_RESOLVE_PAGED) {
                wires[i].paged = true;
                auto& r = wires[i].page;
                r.version = TUNIX_RESOLVE_VERSION;
                r.size = sizeof(r);
                const bool ipv6 = q->type != TU_RESOLVE_A, ipv4 = q->type != TU_RESOLVE_AAAA;
                r.ipv6_total =
                    ipv6 && !aaaa_status && aaaa_kind == TU_RESOLVE_POSITIVE ? aaaa_count : 0;
                r.total = r.ipv6_total + (ipv4 && !a_status ? a_count : 0);
                r.kind = r.total ? unsigned(TU_RESOLVE_POSITIVE) : aaaa_kind;
                if (!r.total)
                    r.status = (ipv4 && a_status) ? a_status : ipv6 ? aaaa_status : 0;
                r.queried_bytes = q->name_bytes;
                memcpy(r.queried, q->name, q->name_bytes);
                CHECK(tunix::dns::encode("canonical.example", r.canonical, r.canonical_bytes));
                return int(100 + i);
            }
            if (q->type == TU_RESOLVE_ADDRESSES) {
                wires[i].coupled = true;
                auto& r = wires[i].addresses;
                r.version = 1;
                r.size = sizeof(r);
                r.kind = TU_RESOLVE_POSITIVE;
                r.queried_bytes = q->name_bytes;
                memcpy(r.queried, q->name, q->name_bytes);
                CHECK(tunix::dns::encode("canonical.example", r.canonical, r.canonical_bytes));
                if (!aaaa_status && aaaa_kind == TU_RESOLVE_POSITIVE) {
                    r.ipv6 |= uint64_t(1) << r.count;
                    CHECK(inet_pton(AF_INET6, "2001:db8::42", r.addresses[r.count++]) == 1);
                }
                if (!a_status)
                    CHECK(inet_pton(AF_INET, "192.0.2.42", r.addresses[r.count++]) == 1);
                if (!r.count)
                    r.status = a_status ? a_status : aaaa_status;
                return int(100 + i);
            }
            auto& r = wires[i].reply;
            r.version = 1;
            r.size = sizeof(r);
            r.type = q->type;
            r.kind = TU_RESOLVE_POSITIVE;
            r.status = q->type == 1 ? a_status : q->type == 28 ? aaaa_status : ptr_status;
            CHECK(tunix::dns::encode("canonical.example", r.canonical, r.canonical_bytes));
            if (q->type == TU_RESOLVE_PTR) {
                uint32_t n;
                CHECK(tunix::dns::encode("reverse.example", r.targets[0], n));
                r.targets_bytes[0] = uint16_t(n);
                r.targets_count = 1;
            } else {
                r.addresses_count = 1;
                CHECK(inet_pton(q->type == 1 ? AF_INET : AF_INET6,
                                q->type == 1 ? "192.0.2.42" : "2001:db8::42", r.addresses[0]) == 1);
                if (q->type == 28 && aaaa_kind != TU_RESOLVE_POSITIVE) {
                    r.kind = aaaa_kind;
                    r.addresses_count = 0;
                }
            }
            return int(100 + i);
        }
    abort();
}

int main() {
    reset();
    hosts = "192.0.2.1 real.example Alias\n2001:db8::1 real.example alias\n";
    services = "http 80/tcp www\nhttp 81/udp www\n";
    addrinfo h{};
    h.ai_flags = AI_CANONNAME;
    addrinfo* list;
    CHECK(!getaddrinfo("ALIAS.", "www", &h, &list) && length(list) == 4 && !queries);
    CHECK(!strcmp(list->ai_canonname, "real.example"));
    CHECK(ntohs(reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_port) == 80);
    CHECK(ntohs(reinterpret_cast<sockaddr_in*>(list->ai_next->ai_addr)->sin_port) == 81);
    freeaddrinfo(list);
    reset();
    a_count = 75;
    aaaa_count = 101;
    h.ai_socktype = SOCK_STREAM;
    CHECK(!getaddrinfo("native.example", nullptr, &h, &list) && length(list) == 176 &&
          list->ai_family == AF_INET6 && (last_flags & TUNIX_RESOLVE_PAGED));
    const auto* item = list;
    for (unsigned i = 0; i < aaaa_count; ++i)
        item = item->ai_next;
    CHECK(item->ai_family == AF_INET && !strcmp(list->ai_canonname, "canonical.example"));
    freeaddrinfo(list);
    bad_second_page = true;
    CHECK(getaddrinfo("native.example", nullptr, &h, &list) == EAI_FAIL && !list);
    reset();
    h = {};
    h.ai_flags = AI_CANONNAME;
    CHECK(!getaddrinfo("native.example", "80", &h, &list) && length(list) == 4 && queries == 1);
    CHECK(!strcmp(list->ai_canonname, "canonical.example"));
    freeaddrinfo(list);
    reset();
    h.ai_family = AF_INET6;
    h.ai_flags = AI_V4MAPPED;
    aaaa_kind = TU_RESOLVE_NODATA;
    CHECK(!getaddrinfo("native.example", "80", &h, &list) && length(list) == 2 &&
          IN6_IS_ADDR_V4MAPPED(&reinterpret_cast<sockaddr_in6*>(list->ai_addr)->sin6_addr));
    freeaddrinfo(list);
    reset();
    h.ai_flags = AI_V4MAPPED | AI_ALL;
    CHECK(!getaddrinfo("native.example", "80", &h, &list) && length(list) == 4);
    freeaddrinfo(list);
    reset();
    h = {};
    h.ai_family = AF_INET;
    a_status = TU_RESOLVE_TIMEOUT;
    CHECK(getaddrinfo("native.example", nullptr, &h, &list) == EAI_AGAIN && !list);
    reset();
    provider = false;
    CHECK(getaddrinfo("native.example", nullptr, &h, &list) == EAI_SYSTEM && errno == ENETUNREACH &&
          !list);
    CHECK(!getaddrinfo("LOCALHOST.", "80", &h, &list));
    freeaddrinfo(list);
    CHECK(!getaddrinfo("192.0.2.1", "80", &h, &list));
    char host[NI_MAXHOST] = "untouched", service[NI_MAXSERV] = "untouched";
    CHECK(getnameinfo(list->ai_addr, list->ai_addrlen, host, sizeof(host), nullptr, 0,
                      NI_NAMEREQD) == EAI_SYSTEM &&
          errno == ENETUNREACH);
    provider = true;
    CHECK(
        !getnameinfo(list->ai_addr, list->ai_addrlen, host, sizeof(host), nullptr, 0, NI_NAMEREQD));
    CHECK(!strcmp(host, "reverse.example") && !strcmp(last_question, "1.2.0.192.in-addr.arpa"));
    strcpy(host, "untouched");
    CHECK(getnameinfo(list->ai_addr, list->ai_addrlen, host, 2, service, sizeof(service), 0) ==
              EAI_OVERFLOW &&
          !strcmp(host, "untouched") && !strcmp(service, "untouched"));
    hosts = "192.0.2.1 local.example local\n";
    services = "http 80/tcp\n";
    CHECK(!getnameinfo(list->ai_addr, list->ai_addrlen, host, sizeof(host), service,
                       sizeof(service), 0) &&
          !strcmp(host, "local.example") && !strcmp(service, "http"));
    freeaddrinfo(list);
    reset();
    h = {};
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    hosts = "192.0.2.10 local.example\n";
    CHECK(!getaddrinfo("local.example", nullptr, &h, &list));
    CHECK(reinterpret_cast<unsigned char*>(
              &reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_addr)[3] == 10);
    freeaddrinfo(list);
    hosts = "192.0.2.11 local.example\n";
    CHECK(!getaddrinfo("local.example", nullptr, &h, &list));
    CHECK(reinterpret_cast<unsigned char*>(
              &reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_addr)[3] == 11);
    freeaddrinfo(list); // No global cache survives a caller filesystem-view change.
    constexpr size_t prefix = 2 * 1024 * 1024;
    auto* large = static_cast<char*>(malloc(prefix + 8192));
    CHECK(large);
    for (size_t row = 0; row < prefix; row += 128) {
        memset(large + row, 'x', 128);
        large[row] = '#';
        large[row + 127] = '\n';
    }
    const char entry[] = "192.0.2.12 canonical.example ";
    memcpy(large + prefix, entry, sizeof(entry) - 1);
    memset(large + prefix + sizeof(entry) - 1, ' ', 7000);
    strcpy(large + prefix + sizeof(entry) - 1 + 7000, "late.example");
    hosts = large; // Alias after both the old file limit and old line limit.
    CHECK(!getaddrinfo("late.example", nullptr, &h, &list) && list && !list->ai_next);
    CHECK(reinterpret_cast<unsigned char*>(
              &reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_addr)[3] == 12);
    freeaddrinfo(list);
    const char service_entry[] = "custom 4242/tcp ";
    memcpy(large + prefix, service_entry, sizeof(service_entry) - 1);
    memset(large + prefix + sizeof(service_entry) - 1, ' ', 7000);
    strcpy(large + prefix + sizeof(service_entry) - 1 + 7000, "late-service");
    hosts = "";
    services = large;
    CHECK(!getaddrinfo("192.0.2.12", "late-service", &h, &list) && list && !list->ai_next);
    CHECK(ntohs(reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_port) == 4242);
    freeaddrinfo(list);
    free(large);
    reset();
    uint8_t wire[256];
    uint32_t bytes;
    char text[NI_MAXHOST];
    CHECK(tunix::dns::encode("a\\046b.\\000x.example.", wire, bytes) &&
          tunix::dns::decode(wire, bytes, text, sizeof(text)) &&
          !strcmp(text, "a\\046b.\\000x.example"));
    CHECK(!tunix::dns::encode("a..b", wire, bytes) && !tunix::dns::encode("a\\999", wire, bytes));
    CHECK(!tunix::dns::encode("a\\0", wire, bytes));
    CHECK(tunix::dns::absolute("host.", 5));
    CHECK(!tunix::dns::absolute("host\\.", 6));
    CHECK(tunix::dns::absolute("host\\\\.", 7));
    reset();
    h = {};
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    CHECK(!getaddrinfo("native.example", nullptr, &h, &list) &&
          (last_flags & TUNIX_RESOLVE_SEARCH));
    freeaddrinfo(list);
    CHECK(!getaddrinfo("native.example.", nullptr, &h, &list) &&
          !(last_flags & TUNIX_RESOLVE_SEARCH));
    freeaddrinfo(list);
    reset();
    h.ai_family = AF_UNSPEC;
    h.ai_flags = AI_ADDRCONFIG;
    CHECK(getaddrinfo("native.example", nullptr, &h, &list) == EAI_NONAME && !queries);
    families = TUNIX_NET_FAMILY_IPV4;
    CHECK(!getaddrinfo("native.example", nullptr, &h, &list) && length(list) == 1 &&
          list->ai_family == AF_INET && queries == 1);
    freeaddrinfo(list);
    h.ai_family = AF_INET6;
    CHECK(getaddrinfo("native.example", nullptr, &h, &list) == EAI_NONAME && queries == 1);
    h.ai_flags |= AI_V4MAPPED;
    CHECK(!getaddrinfo("native.example", nullptr, &h, &list) && length(list) == 1 &&
          IN6_IS_ADDR_V4MAPPED(&reinterpret_cast<sockaddr_in6*>(list->ai_addr)->sin6_addr));
    freeaddrinfo(list);
    puts("PASS: libc hostname/service lookup, mapped families, PTR, error and label boundaries");
}
