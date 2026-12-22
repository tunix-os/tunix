// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Native SOL_SOCKET option. Only the kernel sets this immutable attestation on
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
    uint64_t incarnation; ///< Connecting process, including ordinary account clients.
    uint64_t image;       ///< Exec epoch. Neither this nor incarnation grants a role.
    uint64_t provider;    ///< Exact provider incarnation this connection targets.
};

#ifdef __cplusplus
static_assert(sizeof(tunix_service_peer) == 32);
#endif
