// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/socket.h>

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

struct in_addr {
    in_addr_t s_addr;
}; /* Network byte order. */

struct sockaddr_in {
    sa_family_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
    unsigned char sin_zero[8];
};

struct in6_addr {
    union {
        uint8_t bytes[16];
        uint16_t words[8];
        uint32_t dwords[4];
    } __data;
};

#define s6_addr __data.bytes
#define s6_addr16 __data.words
#define s6_addr32 __data.dwords

struct sockaddr_in6 {
    sa_family_t sin6_family;
    in_port_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id; /* Native interface index, host byte order. */
};

#define INET_ADDRSTRLEN 16
#define INET6_ADDRSTRLEN 46
#define INADDR_ANY ((in_addr_t)0)
#define INADDR_BROADCAST ((in_addr_t)0xffffffffU)
#define INADDR_NONE INADDR_BROADCAST
#define INADDR_LOOPBACK ((in_addr_t)0x7f000001U)
#define IN_MULTICAST(a) ((((in_addr_t)(a)) & 0xf0000000U) == 0xe0000000U)
#define IN6ADDR_ANY_INIT                                                                           \
    {                                                                                              \
        {{0}}                                                                                      \
    }
#define IN6ADDR_LOOPBACK_INIT                                                                      \
    {                                                                                              \
        {{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}}                                                        \
    }
#define IPPROTO_IP 0
#define IPPROTO_ICMP 1
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define IPPROTO_IPV6 41
/* Conventional option numbers. A transport may reject individual options
 * with ENOPROTOOPT when it has no implementation for them. */
enum {
    IP_TOS = 1,
    IP_HDRINCL = 3,
    IP_RECVTOS = 13,
    IP_MULTICAST_IF = 32,
    IP_ADD_SOURCE_MEMBERSHIP = 39,
    IP_DROP_SOURCE_MEMBERSHIP = 40,
    IPV6_MULTICAST_IF = 17,
    IPV6_RECVHOPLIMIT = 51,
    IPV6_RECVTCLASS = 66,
    IPV6_TCLASS = 67
};
#define IP_TTL 2
#define IP_MULTICAST_TTL 33
#define IP_MULTICAST_LOOP 34
#define IP_ADD_MEMBERSHIP 35
#define IP_DROP_MEMBERSHIP 36
#define IPV6_UNICAST_HOPS 16
#define IPV6_MULTICAST_HOPS 18
#define IPV6_MULTICAST_LOOP 19
#define IPV6_JOIN_GROUP 20
#define IPV6_LEAVE_GROUP 21
#define IPV6_ADD_MEMBERSHIP IPV6_JOIN_GROUP
#define IPV6_DROP_MEMBERSHIP IPV6_LEAVE_GROUP
#define IPV6_V6ONLY 26
#define IPPROTO_ICMPV6 58
#define IPPROTO_RAW 255

struct ip_mreq {
    struct in_addr imr_multiaddr, imr_interface;
};
struct ip_mreqn {
    struct in_addr imr_multiaddr, imr_address;
    int imr_ifindex;
};
struct ip_mreq_source {
    struct in_addr imr_multiaddr, imr_interface, imr_sourceaddr;
};
struct ipv6_mreq {
    struct in6_addr ipv6mr_multiaddr;
    unsigned ipv6mr_interface;
};
#ifdef __cplusplus
extern "C" {
#endif
extern const struct in6_addr in6addr_any, in6addr_loopback;
uint16_t htons(uint16_t);
uint16_t ntohs(uint16_t);
uint32_t htonl(uint32_t);
uint32_t ntohl(uint32_t);
#ifdef __cplusplus
}
#endif

static inline int __tunix_in6_prefix_zero(const struct in6_addr* a, unsigned bytes) {
    unsigned i;
    for (i = 0; i < bytes; ++i)
        if (a->s6_addr[i])
            return 0;
    return 1;
}

#define IN6_IS_ADDR_UNSPECIFIED(a) __tunix_in6_prefix_zero((a), 16)

static inline int __tunix_in6_loopback(const struct in6_addr* a) {
    return __tunix_in6_prefix_zero(a, 15) && a->s6_addr[15] == 1;
}

static inline int __tunix_in6_mapped(const struct in6_addr* a) {
    return __tunix_in6_prefix_zero(a, 10) && a->s6_addr[10] == 255 && a->s6_addr[11] == 255;
}

static inline int __tunix_in6_compatible(const struct in6_addr* a) {
    return __tunix_in6_prefix_zero(a, 12) &&
           (a->s6_addr[12] || a->s6_addr[13] || a->s6_addr[14] || a->s6_addr[15] > 1);
}

static inline int __tunix_in6_linklocal(const struct in6_addr* a) {
    return a->s6_addr[0] == 0xfe && (a->s6_addr[1] & 0xc0) == 0x80;
}

static inline int __tunix_in6_sitelocal(const struct in6_addr* a) {
    return a->s6_addr[0] == 0xfe && (a->s6_addr[1] & 0xc0) == 0xc0;
}

static inline int __tunix_in6_scope(const struct in6_addr* a, unsigned scope) {
    return a->s6_addr[0] == 255 && (a->s6_addr[1] & 15) == scope;
}

static inline int __tunix_in6_equal(const struct in6_addr* a, const struct in6_addr* b) {
    unsigned i;
    for (i = 0; i < 16; ++i)
        if (a->s6_addr[i] != b->s6_addr[i])
            return 0;
    return 1;
}

#define IN6_IS_ADDR_LOOPBACK(a) __tunix_in6_loopback(a)
#define IN6_IS_ADDR_V4MAPPED(a) __tunix_in6_mapped(a)
#define IN6_IS_ADDR_V4COMPAT(a) __tunix_in6_compatible(a)
#define IN6_IS_ADDR_LINKLOCAL(a) __tunix_in6_linklocal(a)
#define IN6_IS_ADDR_SITELOCAL(a) __tunix_in6_sitelocal(a)
#define IN6_IS_ADDR_MULTICAST(a) ((a)->s6_addr[0] == 255)
#define IN6_IS_ADDR_MC_NODELOCAL(a) __tunix_in6_scope((a), 1)
#define IN6_IS_ADDR_MC_LINKLOCAL(a) __tunix_in6_scope((a), 2)
#define IN6_IS_ADDR_MC_SITELOCAL(a) __tunix_in6_scope((a), 5)
#define IN6_IS_ADDR_MC_ORGLOCAL(a) __tunix_in6_scope((a), 8)
#define IN6_IS_ADDR_MC_GLOBAL(a) __tunix_in6_scope((a), 14)
#define IN6_ARE_ADDR_EQUAL(a, b) __tunix_in6_equal((a), (b))
