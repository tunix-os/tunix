// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Explicit in-process adapter registration and callback lifetime.
 * Only application-selected code is registered; services cannot inject callbacks.
 * Keep raw dlsym pointer users quiescent separately from admitted adapter calls.
 * Registration/unregistration return zero or positive errno, preserving errno.
 * @see [Loadable adapter contract](service-dispatch.md)
 * @see [Native service author guide](native-services.md)
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/** Explicit application-loaded code, never code supplied by a remote provider.
 * Read/write callbacks must be async-signal-safe and return normally; they may
 * not outlive their call through untracked asynchronous work. The retire hook
 * is sleepable and is called without registry or loader locks.
 * Callbacks use native negative errno results and must preserve descriptor
 * authority, checked user copies and unknown-completion/no-replay semantics. */
enum {
    TU_ADAPTER_NOT_SUBMITTED,
    TU_ADAPTER_REJECTED,
    TU_ADAPTER_COMPLETED,
    TU_ADAPTER_UNKNOWN
};
/** Callback outcome; only no-effect states authorize fallback. */
struct tunix_adapter_result {
    uint32_t state, reserved; ///< TU_ADAPTER_* outcome and a mandatory-zero field.
    int64_t value; ///< Completed byte count or native negative errno.
};
/** Versioned local callbacks copied by registration and protected by a loader pin. */
struct tunix_service_adapter {
    uint32_t version, bytes, flags, reserved; ///< Version 1, struct size, then two zeros.
    struct tunix_adapter_result (*read)(int, void*, size_t);
    struct tunix_adapter_result (*write)(int, const void*, size_t);
    /** Called after admission closes and calls drain. Return a positive errno
     * to retain the registration/pin for retry. Zero proves all owned bindings
     * and asynchronous work retired; no callback may run after that return. */
    int (*retire)(void);
};
#ifdef __cplusplus
extern "C" {
#endif
/** Return zero or positive errno, leaving errno unchanged. module is a live
 * dlopen handle. All callbacks must belong to its pinned dependency closure.
 * Not async-signal-safe. Unregister never waits for active calls: EBUSY leaves
 * admission closed and the code pinned until a later successful retry. */
int tunix_service_adapter_register(void* module, const struct tunix_service_adapter*, uint64_t*);
/** Close admission and attempt retirement of an exact process-owned registration.
 * @return Zero, EBUSY while calls/cleanup remain, or another positive errno.
 * Inherited registrations cannot be reclaimed by the fork child.
 */
int tunix_service_adapter_unregister(uint64_t);
#ifdef __cplusplus
}
static_assert(sizeof(tunix_service_adapter) == 40);
static_assert(sizeof(tunix_adapter_result) == 16);
#endif
