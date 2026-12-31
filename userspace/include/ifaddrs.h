// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <net/if.h>
#include <sys/socket.h>

/** One address in an owned snapshot. Strings and socket addresses live until
 * freeifaddrs(). IPv6 link-local addresses include the interface scope ID. */
struct ifaddrs {
    struct ifaddrs* ifa_next;
    char* ifa_name;
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;

    union {
        struct sockaddr* ifu_broadaddr;
        struct sockaddr* ifu_dstaddr;
    } ifa_ifu;

    void* ifa_data;
};

#define ifa_broadaddr ifa_ifu.ifu_broadaddr
#define ifa_dstaddr ifa_ifu.ifu_dstaddr

#ifdef __cplusplus
extern "C" {
#endif
/** Inspect the active network context. Returns 0 with a possibly empty list
 * of IPv4 and IPv6 addresses, or -1 with errno and no partial snapshot. */
int getifaddrs(struct ifaddrs**);
/** Release a list returned by getifaddrs(). Accepts a null pointer. */
void freeifaddrs(struct ifaddrs*);
#ifdef __cplusplus
}
#endif
