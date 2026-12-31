// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <ifaddrs.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/network_management.h>
#include <unistd.h>

namespace {
// Links and addresses can cross page boundaries and appear in either order.
// Join by provider-local identity after enumeration, without a second RPC per
// address. The attachment check prevents naming a replacement interface.
struct Link {
    uint64_t id, attachment;
    unsigned flags;
    char name[IF_NAMESIZE];
};

int compare_links(const void* a, const void* b) {
    const auto x = static_cast<const Link*>(a)->id;
    const auto y = static_cast<const Link*>(b)->id;
    return (x > y) - (x < y);
}

union Address {
    sockaddr_in v4;
    sockaddr_in6 v6;
};

struct Entry {
    ifaddrs row; // First member, released by freeifaddrs.
    Link link;
    Address address, mask;
    sockaddr_in broadcast;
};

struct Snapshot {
    Link* links = nullptr;
    size_t count = 0, capacity = 0;
    ifaddrs* head = nullptr;
    ifaddrs** tail = &head;

    ~Snapshot() {
        free(links);
        freeifaddrs(head);
    }

    int add_link(const tunix_net_record& r) {
        static_assert(sizeof(r.name) == IF_NAMESIZE);
        if (!memchr(r.name, 0, sizeof(r.name)))
            return EIO;
        if (count == capacity) {
            const size_t next = capacity ? capacity * 2 : 4;
            auto* grown = static_cast<Link*>(reallocarray(links, next, sizeof(Link)));
            if (!grown)
                return ENOMEM;
            links = grown;
            capacity = next;
        }
        auto& link = links[count++];
        link.id = r.interface_id;
        link.attachment = r.attachment;
        link.flags = (r.flags & TUNIX_NET_UP ? IFF_UP : 0) |
                     (r.flags & TUNIX_NET_LOOPBACK ? IFF_LOOPBACK : IFF_BROADCAST);
        memcpy(link.name, r.name, sizeof(link.name));
        return 0;
    }

    Entry* append(uint64_t id, uint64_t attachment) {
        auto* e = static_cast<Entry*>(calloc(1, sizeof(Entry)));
        if (!e)
            return nullptr;
        e->link.id = id;
        e->link.attachment = attachment;
        e->row.ifa_addr = reinterpret_cast<sockaddr*>(&e->address);
        e->row.ifa_netmask = reinterpret_cast<sockaddr*>(&e->mask);
        *tail = &e->row;
        tail = &e->row.ifa_next;
        return e;
    }

    int read_links_and_ipv4(int fd) {
        tunix_net_message page{};
        page.version = TUNIX_NET_VERSION;
        page.size = sizeof(page);
        page.operation = TU_NET_SNAPSHOT;
        do {
            if (tunix_network_management(fd, &page))
                return errno;
            if (page.count > sizeof(page.records) / sizeof(page.records[0]))
                return EIO;
            for (unsigned i = 0; i < page.count; ++i) {
                const auto& r = page.records[i];
                if (r.kind == TU_NET_LINK) {
                    if (int error = add_link(r))
                        return error;
                } else if (r.kind == TU_NET_ADDRESS) {
                    if (r.prefix > 32)
                        return EIO;
                    Entry* e = append(r.interface_id, r.attachment);
                    if (!e)
                        return ENOMEM;
                    e->address.v4.sin_family = e->mask.v4.sin_family = AF_INET;
                    e->address.v4.sin_addr.s_addr = htonl(r.address);
                    e->mask.v4.sin_addr.s_addr =
                        htonl(r.prefix ? UINT32_MAX << (32 - r.prefix) : 0);
                }
            }
        } while (page.cursor);
        return 0;
    }

    int read_ipv6(int fd) {
        tunix_net_message page{};
        page.version = TUNIX_NET_VERSION;
        page.size = sizeof(page);
        page.operation = TU_NET_IPV6;
        page.ipv6.operation = TU_NET_IPV6_SHOW;
        do {
            if (tunix_network_management(fd, &page))
                return errno;
            const auto& v6 = page.ipv6;
            if (v6.count > sizeof(v6.records) / sizeof(v6.records[0]))
                return EIO;
            for (unsigned i = 0; i < v6.count; ++i) {
                const auto& r = v6.records[i];
                if (r.kind != TU_NET_ADDRESS)
                    continue;
                if (r.prefix > 128)
                    return EIO;
                Entry* e = append(r.interface_id, r.attachment);
                if (!e)
                    return ENOMEM;
                auto& address = e->address.v6;
                auto& mask = e->mask.v6;
                address.sin6_family = mask.sin6_family = AF_INET6;
                memcpy(address.sin6_addr.s6_addr, r.address, sizeof(r.address));
                if (IN6_IS_ADDR_LINKLOCAL(&address.sin6_addr)) {
                    if (r.interface_id > UINT32_MAX)
                        return EOVERFLOW;
                    address.sin6_scope_id = r.interface_id;
                }
                memset(mask.sin6_addr.s6_addr, 0xff, r.prefix / 8);
                if (r.prefix % 8)
                    mask.sin6_addr.s6_addr[r.prefix / 8] = uint8_t(0xffu << (8 - r.prefix % 8));
            }
        } while (page.cursor);
        return 0;
    }

    int collect(int fd) {
        // Each snapshot has its own generation and continuation cursor. Keep
        // the same provider and network context for the whole operation.
        if (int error = read_links_and_ipv4(fd))
            return error;
        if (int error = read_ipv6(fd))
            return error;
        if (!count)
            return head ? EAGAIN : 0;
        if (count > 1)
            qsort(links, count, sizeof(Link), compare_links);
        for (auto* row = head; row; row = row->ifa_next) {
            auto* e = reinterpret_cast<Entry*>(row);
            auto* link =
                static_cast<Link*>(bsearch(&e->link, links, count, sizeof(Link), compare_links));
            if (!link || link->attachment != e->link.attachment)
                return EAGAIN;
            memcpy(e->link.name, link->name, sizeof(link->name));
            row->ifa_name = e->link.name;
            row->ifa_flags = link->flags;
            if (row->ifa_addr->sa_family == AF_INET && (link->flags & IFF_BROADCAST)) {
                e->broadcast.sin_family = AF_INET;
                e->broadcast.sin_addr.s_addr =
                    e->address.v4.sin_addr.s_addr | ~e->mask.v4.sin_addr.s_addr;
                row->ifa_broadaddr = reinterpret_cast<sockaddr*>(&e->broadcast);
            }
        }
        return 0;
    }
};
} // namespace

extern "C" int getifaddrs(ifaddrs** out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    *out = nullptr;
    const int fd = tunix_network_management_open(TUNIX_NET_INSPECT);
    if (fd < 0)
        return -1;
    Snapshot snapshot;
    const int error = snapshot.collect(fd);
    close(fd);
    if (error) {
        errno = error;
        return -1;
    }
    *out = snapshot.head;
    snapshot.head = nullptr;
    return 0;
}

extern "C" void freeifaddrs(ifaddrs* head) {
    while (head) {
        auto* next = head->ifa_next;
        free(head);
        head = next;
    }
}
