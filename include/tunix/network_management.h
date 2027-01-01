// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/sysctl.h>
#include <tunix/resolver.h>

/** Native network administration, separate from socket-use and NIC authority.
 * Names and identities below are observations, never capabilities. A management
 * descriptor retains an exact provider incarnation across transfer/fork/exec;
 * it cannot reconnect to a replacement provider. See docs/network-configuration.md.
 */
#define TUNIX_NET_VERSION 1u
#define TUNIX_NET_INSPECT 1u
#define TUNIX_NET_CONFIGURE 2u
#define TUNIX_NET_UP 1u
#define TUNIX_NET_LOOPBACK 2u
#define TUNIX_NET_DHCP 4u
#define TUNIX_NET_LEARNED 8u

enum tunix_net_operation {
    TU_NET_SNAPSHOT = 1, ///< Enumerate link/address/route records at one generation.
    TU_NET_REPLACE = 2,  ///< Atomically replace configuration at the exact generation.
    TU_NET_NEIGHBORS = 3,
    TU_NET_FLUSH_NEIGHBORS = 4,
    TU_NET_TUNING = 5,  ///< Scoped typed controls; WRITE requires configure authority.
    TU_NET_RESOLVER = 6, ///< DNS snapshot/replace; mutation requires configure authority.
    TU_NET_CONFIG_SNAPSHOT = 7, ///< Static record set suitable for REPLACE.
    TU_NET_DHCP4 = 8, ///< DHCP client inspection and asynchronous commands.
    TU_NET_IPV6 = 9, ///< Additive IPv6 configuration, observation and DHCPv6 control.
    TU_NET_RESOLVER6 = 10, ///< Dual-family DNS policy; existing v1 operation stays intact.
    TU_NET_CONFIG_DUMP = 11, ///< Paginated static policy for sealed-vector edits.
    TU_NET_RESOLVER_DUMP = 12 ///< Variable-length DNS policy observation.
};

enum tunix_net_dhcp4_operation {
    TU_NET_DHCP4_SHOW, TU_NET_DHCP4_RENEW, TU_NET_DHCP4_RELEASE,
    TU_NET_DHCP4_SHOW_DNS ///< Read a DNS page at the exact configuration generation.
};
enum tunix_net_dhcp4_state {
    TU_NET_DHCP4_DISABLED, TU_NET_DHCP4_DISCOVERING, TU_NET_DHCP4_REQUESTING,
    TU_NET_DHCP4_PROBING, TU_NET_DHCP4_PUBLISHING, TU_NET_DHCP4_BOUND,
    TU_NET_DHCP4_RENEWING, TU_NET_DHCP4_REBINDING, TU_NET_DHCP4_DECLINING,
    TU_NET_DHCP4_RELEASING, TU_NET_DHCP4_WITHDRAWING, TU_NET_DHCP4_COOLING
};

/** An exact admitted interface. SHOW returns current state and an optional
 * active lease, including the first DNS page. SHOW_DNS uses the outer cursor
 * as a DNS index with zero on the last response; dns_count counts this page.
 * Renew/release are asynchronous and require configure authority. */
struct tunix_net_dhcp4 {
    uint64_t interface_id, attachment;
    uint32_t operation, state;
    uint32_t address, server, prefix, mtu;
    uint64_t renew_at, rebind_at, expires_at;
    uint32_t dns_count, dns[8], reserved;
};

enum tunix_net_ipv6_operation {
    TU_NET_IPV6_SHOW, TU_NET_IPV6_ADDRESS_ADD, TU_NET_IPV6_ADDRESS_DELETE,
    TU_NET_IPV6_ROUTE_ADD, TU_NET_IPV6_ROUTE_DELETE, TU_NET_IPV6_DHCP_MODE,
    TU_NET_IPV6_DHCP_RENEW, TU_NET_IPV6_DHCP_RELEASE,
    TU_NET_IPV6_REPLACE_MANUAL ///< One preflighted manual address/route set and DHCP mode.
};
enum tunix_net_dhcp6_mode { TU_NET_DHCP6_DISABLED, TU_NET_DHCP6_AUTO,
                           TU_NET_DHCP6_INFORMATION, TU_NET_DHCP6_ADDRESSES };

/** Observable DHCPv6 lifecycle; commands start work asynchronously. */
enum tunix_net_dhcp6_state {
    TU_NET_DHCP6_STATE_DISABLED, TU_NET_DHCP6_SOLICITING, TU_NET_DHCP6_SELECTING,
    TU_NET_DHCP6_REQUESTING, TU_NET_DHCP6_PUBLISHING, TU_NET_DHCP6_BOUND,
    TU_NET_DHCP6_RENEWING, TU_NET_DHCP6_REBINDING, TU_NET_DHCP6_INFORMING,
    TU_NET_DHCP6_RELEASING, TU_NET_DHCP6_DECLINING, TU_NET_DHCP6_COOLING
};

/** IPv6 bytes use network order. Absolute lifetimes use monotonic nanoseconds;
 * UINT64_MAX means infinity. Address flags: low byte=state (1 tentative,
 * 2 preferred, 3 deprecated, 4 duplicate); next byte=origin (0 link-local,
 * 1 manual, 2 SLAAC, 3 DHCPv6). Route flags distinguish learned (8) policy.
 * Scope is the exact interface identity, not encoded in address bytes. */
struct tunix_net_ipv6_record {
    uint64_t interface_id, attachment;
    uint32_t kind, flags;
    uint8_t address[16], gateway[16];
    uint64_t preferred_until, valid_until;
    uint32_t metric, prefix, mtu, reserved;
};

/** TU_NET_IPV6 payload. SHOW pages records using the outer cursor/generation.
 * Mutations require the exact outer generation and admitted attachment stamp.
 * state is tunix_net_dhcp6_state; mode is tunix_net_dhcp6_mode. Timers are
 * absolute monotonic nanoseconds (UINT64_MAX disables a timer). REPLACE_MANUAL
 * replaces this link's manual set, retaining separately owned learned policy.
 * An uncertain copyout is not permission to replay a mutation; inspect first.
 */
struct tunix_net_ipv6 {
    uint32_t operation, mode, state, count;
    uint64_t interface_id, attachment, renew_at, rebind_at;
    struct tunix_net_ipv6_record records[48];
};

enum tunix_net_kind { TU_NET_LINK = 1, TU_NET_ADDRESS = 2, TU_NET_ROUTE = 3, TU_NET_NEIGHBOR = 4 };

/** Fixed-size extensible record. IPv4 integers use network-significance order,
 * independent of host byte order; MAC bytes use wire order. Unused fields are
 * zero. Link identity/generation/MAC are immutable, including in replacements.
 * Address order defines primary selection within each subnet. Route flags are
 * zero; connected routes are explicit records. No userspace pointers cross IPC.
 */
struct tunix_net_record {
    uint64_t interface_id, attachment;
    uint32_t kind, flags;
    uint32_t address, gateway, metric, prefix, mtu;
    uint8_t mac[6];
    uint8_t reserved[6];
    char name[16];
    uint64_t received, transmitted;
};

enum tunix_dns_dump_kind {
    TU_NET_DNS_HEADER, TU_NET_DNS_UPSTREAMS, TU_NET_DNS_SUFFIXES, TU_NET_DNS_MEMBERS,
    TU_NET_DNS_HTTPS
};

/** Obtain the header at cursor/generation zero. Read each remaining kind at
 * the exact returned generation, with count and cursor carrying one page.
 * Each kind has its own zero-based cursor and returns zero on the final page. */
struct tunix_dns_dump {
    uint32_t kind, reserved;
    union {
        struct tunix_dns_policy_header header;
        struct tunix_dns_upstream upstreams[64];
        struct tunix_dns_suffix suffixes[20];
        uint32_t members[64];
        uint8_t https[64]; ///< Byte offsets in the packed HTTPS URL table.
    };
};

/** One bounded transport envelope, not an interface/address quota. SNAPSHOT starts
 * with cursor/generation zero and continues with both values from each reply.
 * CONFIG_SNAPSHOT fails with E2BIG if the static policy will not fit one page.
 * NEIGHBORS pages retain the returned generation;
 * their cache entries are live observations, not a frozen multi-page snapshot.
 * A zero output cursor ends enumeration. REPLACE carries a complete generation
 * in this initial protocol; excess records are rejected without mutation.
 * Configuration never persists implicitly. A failed copyout after REPLACE may
 * have committed: inspect the generation; never blindly replay the request.
 */
struct tunix_net_message {
    uint32_t version, size, operation, flags;
    uint64_t provider, generation, cursor, quiet_remaining_ns;
    uint32_t count, reserved;

    union {
        struct tunix_net_record records[64];
        struct tunix_sysctl_request tuning;
        struct tunix_dns_config resolver;
        struct tunix_net_dhcp4 dhcp4;
        struct tunix_net_ipv6 ipv6;
        struct tunix_dns_config6 resolver6;
        struct tunix_dns_dump resolver_dump;
    };
};

enum tunix_net_vector_kind {
    TU_NET_VECTOR_IPV4 = 4, TU_NET_VECTOR_IPV6 = 6, TU_NET_VECTOR_DNS = 53
};

/** Atomic replacement from a sealed Tunix shared object. IPv4 replaces the
 * complete static policy and requires zero interface/attachment/mode. IPv6
 * replaces one link's manual policy using the given DHCP mode. Count is in
 * records for IP and in bytes for DNS, beginning at offset zero of a
 * nonresizable shared object. DNS carries a complete tunix_dns_policy_header
 * and its referenced arrays, with zero interface, attachment and mode.
 * Supply -1 as records_fd for an empty IPv6 replacement. */
struct tunix_net_vector {
    uint32_t version, size, kind, mode;
    uint64_t provider, generation, interface_id, attachment, count;
    int32_t records_fd;
    uint32_t reserved;
};

#ifdef __cplusplus
static_assert(sizeof(tunix_net_record) == 88);
static_assert(sizeof(tunix_net_ipv6_record) == 88);
static_assert(sizeof(tunix_net_message) == 5688);
static_assert(sizeof(tunix_net_vector) == 64);
extern "C" {
#endif
/** Open against the process's selected network context. New admission requires
 * ambient (non-confined) authority; configure additionally requires effective
 * UID 0 in an ordinary process or signed init. A retained descriptor can be attenuated through ordinary FD rights and
 * explicitly delegated into confinement. The result starts CLOEXEC.
 */
int tunix_network_management_open(unsigned rights);
/** Synchronous copied request. Inspection requires READ; mutation also requires
 * WRITE and the descriptor's original configure authority. Returns 0/-1. */
int tunix_network_management(int descriptor, struct tunix_net_message* message);
/** Synchronous edit. An uncertain outcome requires observation before retry. */
int tunix_network_replace_vector(int descriptor, const struct tunix_net_vector* request);
#ifdef __cplusplus
}
#endif
