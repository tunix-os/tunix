// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Protected direct-binding enrollment, notification and retirement ABI.
 * Protocol numbers select reviewed backends; real descriptor/role checks grant
 * access. Peer-writable pages must never supply trusted mapping addresses.
 * The C wrapper returns -1 with errno on failure, unlike raw negative syscalls.
 * @see [Binding and callback lifetime](service-dispatch.md)
 * @see [Native service author guide](native-services.md)
 */
#pragma once
#include <stdint.h>

/** Kernel-owned binding authority. Peer-writable protocol pages never supply
 * trusted client pointers. Layout is shared by the first direct adapters. */
struct tunix_service_control_page {
    uint32_t open, waiter; ///< Admission flag and mediated-wait notification state.
    uint64_t identity, request_address, response_address; ///< Kernel-published identity and mapping addresses.
    uint32_t descriptor, rights, flags,
        protocol; ///< Kernel-published socket kind.
    uint64_t receive_cursor; ///< Optional TCP receive cursor mapping.
    uint64_t receive_data; ///< RO receive mapping; low 12 bits carry its page count.
};

/** Native enrollment/wait API. Interface IDs select protocols, never authority.
 * ENROLL uses descriptor and zero identity/control/sequence; WAIT/KICK use the
 * returned interface/identity, descriptor=-1 and control=0. RELEASE uses the same
 * fields with sequence=0 and retires only this process-owned binding, not its FD. All reserved fields
 * and flags must be zero. Only the kernel publishes addresses in ENROLL output.
 *
 * UNIX WAIT takes sequence=0. It parks without a cursor claim and returns a
 * readiness hint or EINTR. Recheck the stream before receiving. For UNIX WAIT
 * and KICK the native TU_SERVICE_CONTROL call also accepts (TU_SERVICE_BINDING,
 * operation, identity, TU_INTERFACE_UNIX) in place of the record pointer and
 * zero scope. Both forms check the same live, process-owned binding. */
enum {
    TU_BINDING_ENROLL,
    TU_BINDING_WAIT,
    TU_BINDING_KICK,
    TU_BINDING_RELEASE,
    TU_BINDING_RECEIVE_WINDOW,
    /// Return the client VA with the page count in its low 12 bits.
    TU_BINDING_TRANSMIT_WINDOW,
    /** UNIX scalar notification only. Wait for readable data on a
     * poll-authorized binding, even on O_NONBLOCK. Recheck readiness
     * on return. Unlike a read, interruption is never auto-restarted. */
    TU_BINDING_POLL_READ
};

enum {
    TU_INTERFACE_TERMINAL = 1,
    TU_INTERFACE_STREAM = 2,
    TU_INTERFACE_NETWORK_V1 = 3, ///< Retired per-socket layout; enrollment returns ENOTSUP.
    TU_INTERFACE_NETWORK = 4,    ///< Grouped owner lanes with explicit member identities.
    TU_INTERFACE_UNIX = 5,       ///< Negotiated local streams, see tunix/socket_options.h.
    /** ENROLL only. Select a built-in protocol by descriptor in one call.
     * The result names the actual interface to use for later operations.
     * Returns ENOTSUP when the descriptor has no eligible direct provider. */
    TU_INTERFACE_FD = 6,
    /** Render ENROLL takes a minimum record count in sequence on the client,
     * or a peer offer identity on the provider. KICK accepts the scalar form. */
    TU_INTERFACE_RENDER_QUEUE = 7
};

/** Version-1 operation record; initialize all reserved and unused fields to zero. */
struct tunix_service_binding {
    uint32_t version, bytes, interface, flags;
    int32_t descriptor; ///< ENROLL source FD; -1 for operations on an existing identity.
    uint32_t reserved;
    uint64_t identity, control; ///< Binding key and ENROLL-only protected control output.
    /** WAIT response sequence or RECEIVE_WINDOW read size. Render queue
     * enrollment passes the minimum and returns the actual record count.
     * RELEASE and KICK require zero. */
    uint32_t sequence, reserved2;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_service_binding) == 48);
extern "C" {
#endif
long tunix_service_binding_control(unsigned operation, struct tunix_service_binding*);
#ifdef __cplusplus
}
#endif
