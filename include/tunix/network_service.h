/** @file
 * Controlled network-service launch and delegated-peer attestation.
 * This is NIC connection setup, not an Internet socket or configuration ABI.
 * Caller must be the original authorized supervisor of each supplied NIC scope.
 * Zero scopes launches a loopback-only provider.
 */
#pragma once
#include <stdint.h>
#include <tunix/service.h>

#define TUNIX_NETWORK_LAUNCH_VERSION 1
#define TUNIX_NETWORK_LAUNCH_VECTOR_VERSION 2

/** Launch input copied before publication; duplicate device identities are invalid. */
struct tunix_network_launch {
    uint32_t version, size; ///< Exact version and structure size.
    uint32_t count, flags;  ///< Zero to two scopes; flags must be zero.
    int32_t scopes[2];      ///< NIC supervisor scopes; unused entries are -1.
    uint64_t reserved;      ///< Must be zero.
};

/** Version 2 launch request. scope_vector points to count int32_t descriptors
 * in the caller's address space. It is zero for a loopback-only launch.
 */
struct tunix_network_launch_vector {
    uint32_t version, size;
    uint32_t count, flags; ///< Flags must be zero.
    uint64_t scope_vector;
    uint64_t reserved; ///< Must be zero.
};

/* Native SOL_SOCKET option. Only the kernel sets this immutable attestation on
 * an accepted service transport. It is not a PID lookup or a UID-based role claim.
 * Zero fields mean no delegated service authority. */
#define TUNIX_SO_SERVICE_PEER 0x54550001
#define TUNIX_SERVICE_PEER_DELEGATED 1u
#define TUNIX_SERVICE_PEER_SUPERVISOR 2u
#define TUNIX_SERVICE_PEER_REMOTE_AUTH 4u
#define TUNIX_SERVICE_PEER_SESSION_MONITOR 8u /* Approved monitor with a listener handoff. */

/** Immutable accepted-endpoint snapshot; never a transferable authority token. */
struct tunix_service_peer {
    uint32_t role, flags; ///< Authenticated role and delegation flag, or both zero.
    uint64_t incarnation; ///< Connecting service incarnation, not a reusable PID.
    uint64_t image;       ///< Image epoch captured while exec is excluded.
    uint64_t provider;    ///< Exact provider incarnation this connection targets.
};

/** Init delegates a fresh NIC snapshot into an existing network incarnation.
 * descriptor is output in the recipient's table, not the caller's. Notify the
 * authenticated recipient through its control endpoint after successful return.
 */
struct tunix_network_delegate {
    uint32_t version, size;           ///< Version 1 and exact structure size.
    int32_t network_scope, nic_scope; ///< Original supervisor directories.
    int32_t descriptor;               ///< Input -1; output FD in the recipient process.
    uint32_t reserved;                ///< Must be zero.
    uint64_t recipient;               ///< Input zero; output exact network incarnation.
};
#ifdef __cplusplus
static_assert(sizeof(tunix_network_launch) == 32);
static_assert(sizeof(tunix_network_launch_vector) == 32);
static_assert(sizeof(tunix_network_delegate) == 32);
static_assert(sizeof(tunix_service_peer) == 32);
extern "C" {
#endif
/** Init-only fresh scope installation in an existing network incarnation.
 * Does not notify the recipient or reconnect any existing queue. Returns 0/-1.
 */
int tunix_service_delegate_nic(struct tunix_network_delegate*);
/** Init-only controlled launch. Child scopes are nontransferable/CLOEXEC snapshots;
 * failed preparation leaves no running child. Returns 0 or -1 with errno.
 */
int tunix_service_start_network(const struct tunix_network_launch*, struct tunix_service_launch*);
int tunix_service_start_network_vector(const struct tunix_network_launch_vector*,
                                       struct tunix_service_launch*);
#ifdef __cplusplus
}
#endif
