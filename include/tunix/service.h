// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Controlled service launch ABI, not an arbitrary third-party service registry.
 * Launch authorization comes from compiled policy and the caller's current role.
 * Numeric role IDs and endpoint snapshots confer no additional authority.
 * C wrappers return -1 with errno on failure; output handles are valid only on
 * successful return. The supervisor owns their cleanup and child collection.
 * @see [Service image and launch policy](service-identity.md)
 * @see [Native service author guide](native-services.md)
 */
#pragma once
#include <stdint.h>

/* Kernel-controlled role instances, separate from private IPC service scopes.
 * START chooses a compiled launch entry: no caller argv/env/FD or image inputs.
 * It returns a child PID for ordinary waitpid. SELF returns only the caller's
 * active role; a numeric role is not transferable authority. */
enum tunix_service_role_id {
    TU_ROLE_NONE = 0, TU_ROLE_INIT = 1, TU_ROLE_EDU = 2, TU_ROLE_NIC = 3,
    TU_ROLE_TERMINAL = 4, TU_ROLE_INPUT = 5, TU_ROLE_COMPATIBILITY = 6, TU_ROLE_STREAM = 7, TU_ROLE_NETWORK = 8, TU_ROLE_USER = 9, TU_ROLE_STORAGE = 10,
    TU_ROLE_GPU = 11
};

enum tunix_service_operation {
    TU_SERVICE_SELF = 0,
    TU_SERVICE_START = 1,
    TU_SERVICE_START_DEVICE = 2,
    TU_SERVICE_RESTART_DEVICE = 3,
    TU_SERVICE_QUERY = 4,
    TU_SERVICE_TERMINAL = 5,
    TU_SERVICE_INPUT = 6,
    TU_SERVICE_START_PROVIDER = 7,
    TU_SERVICE_RESTART_PROVIDER = 8,
    TU_SERVICE_BINDING = 9,
    TU_SERVICE_STREAM = 10,
    TU_SERVICE_START_NETWORK = 11,
    TU_SERVICE_NIC_QUEUE = 12,
    TU_SERVICE_DELEGATE_NIC = 13,
    TU_SERVICE_NETWORK_SOCKET = 14,
    TU_SERVICE_START_STORAGE = 15,
    TU_SERVICE_DEVICE_COUNT = 16,
    TU_SERVICE_DISPLAY_ATTACH = 17,
    TU_SERVICE_START_DISPLAY_TERMINAL = 18,
    TU_SERVICE_REBIND_DISPLAY_TERMINAL = 19
};

/** Output only. Descriptor numbers are tentative until successful return. The
 * scope is a private connection directory; it cannot publish names. Only its
 * original authorized supervisor can replace a retired provider. Existing
 * connections retain their old peer. Restart returns the same scope descriptor.
 * Closing stop requests shutdown; ready supplies one byte after activation. */
struct tunix_service_launch {
    int32_t pid, scope, stop, ready; ///< Child PID, connection directory and supervision pipe FDs.
    uint32_t uid, reserved; ///< Kernel-selected credential and reserved output field.
    uint64_t instance; ///< Exact role incarnation; compare it during connection setup.
};

/** Identity snapshot, not authority. Query again after a failed setup race; never
 * replay a submitted request merely because the endpoint acquired a new owner. */
struct tunix_service_endpoint {
    int32_t pid;
    uint32_t uid;
    uint64_t instance;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_service_launch) == 32);
extern "C" {
#endif
int tunix_service_role(void);
/** Launch an authorized compiled entry; success returns the child PID. */
int tunix_service_start(uint32_t role);
/** Start the signed terminal with lookup authority on this GPU incarnation. */
int tunix_start_display_terminal(int gpu_scope);
int tunix_rebind_display_terminal(int gpu_scope);
/** Count boot-admitted bindings for a role the caller is authorized to launch. */
int tunix_service_device_count(uint32_t role);
int tunix_service_start_device(uint32_t role, struct tunix_service_launch* result);
int tunix_service_restart_device(uint32_t role, int scope, struct tunix_service_launch* result);
int tunix_service_start_provider(uint32_t role, struct tunix_service_launch* result);
int tunix_service_restart_provider(uint32_t role, int scope, struct tunix_service_launch* result);
/** Snapshot the provider named by a connection directory; not a health guarantee. */
int tunix_service_query(int scope, struct tunix_service_endpoint* result);
#ifdef __cplusplus
}
#endif
