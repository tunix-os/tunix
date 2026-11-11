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
    TU_NET_DHCP4 = 8 ///< DHCP client inspection and asynchronous commands.
};

enum tunix_net_dhcp4_operation { TU_NET_DHCP4_SHOW, TU_NET_DHCP4_RENEW, TU_NET_DHCP4_RELEASE };
enum tunix_net_dhcp4_state {
    TU_NET_DHCP4_DISABLED, TU_NET_DHCP4_DISCOVERING, TU_NET_DHCP4_REQUESTING,
    TU_NET_DHCP4_PROBING, TU_NET_DHCP4_PUBLISHING, TU_NET_DHCP4_BOUND,
    TU_NET_DHCP4_RENEWING, TU_NET_DHCP4_REBINDING, TU_NET_DHCP4_DECLINING,
    TU_NET_DHCP4_RELEASING, TU_NET_DHCP4_WITHDRAWING, TU_NET_DHCP4_COOLING
};

/** An exact admitted interface. SHOW returns current state and an optional
 * active lease. Renew/release are asynchronous and require configure authority. */
struct tunix_net_dhcp4 {
    uint64_t interface_id, attachment;
    uint32_t operation, state;
    uint32_t address, server, prefix, mtu;
    uint64_t renew_at, rebind_at, expires_at;
    uint32_t dns_count, dns[8], reserved;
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

/** One bounded transport envelope, not an interface/address quota. SNAPSHOT starts
 * with cursor/generation zero. NEIGHBORS pages retain the returned generation;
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
    };
};

#ifdef __cplusplus
static_assert(sizeof(tunix_net_record) == 88);
static_assert(sizeof(tunix_net_message) == 5688);
extern "C" {
#endif
/** Open against the process's selected network context. New admission requires
 * ambient (non-confined) authority; configure additionally requires effective
 * UID 0. A retained descriptor can be attenuated through ordinary FD rights and
 * explicitly delegated into confinement. The result starts CLOEXEC.
 */
int tunix_network_management_open(unsigned rights);
/** Synchronous copied request. Inspection requires READ; mutation also requires
 * WRITE and the descriptor's original configure authority. Returns 0/-1. */
int tunix_network_management(int descriptor, struct tunix_net_message* message);
#ifdef __cplusplus
}
#endif
