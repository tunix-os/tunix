// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_metadata.h>

/** Optional flag in tunix_display_metadata.flags. The default inventory
 * describes the next ordinary open (including the recovery console).
 * A desktop timing is local to a single presentation lease. Losing that
 * lease must never leave the next owner dependent on a user's preferences. */
#define TU_DISPLAY_DESKTOP_MODES 128u

/** Both operations use tunix_display_checked_open. TEST is read-only,
 * checks the same revision and geometry as OPEN and returns a sink record.
 * OPEN also requires the assigned image's display grant and an idle output.
 * A successful test reserves no hardware. */
#define TU_DISPLAY_DESKTOP_TEST 10u
#define TU_DISPLAY_DESKTOP_OPEN 11u

/** Persistent matches are hints only. No field conveys hardware authority.
 * The driver hashes validated monitor identification locally. A provider may
 * supply a durable connector key for identical or unidentified monitors.
 * Zero means unavailable. The raw EDID never reaches regular applications. */
struct tunix_display_sink {
    uint32_t version, error;
    uint64_t identity, connector;
};

/** Signed display policy can withdraw the stalled seat's presentation
 * channels. Match a process incarnation, never a recycled numeric PID. */
#define TU_DISPLAY_DESKTOP_REVOKE 12u

struct tunix_display_revoke_request {
    uint32_t version, reserved;
    uint64_t provider, process;
};

struct tunix_display_pool;
#ifdef __cplusplus
extern "C" {
#endif

/** Validate a mode on the delegated scope. Width and height are physical
 * pixels. Only TU_DISPLAY_CUSTOM_MODE permits overriding them. Returns
 * 0 or -1 with errno, including ESTALE for an obsolete inventory. */
int tunix_display_test_mode(int scope, unsigned connector, const struct tunix_display_metadata*,
                            int accelerated, struct tunix_display_sink*);

/** Open a tested, lease-local timing. Pass either gpu or both software
 * results. On success exactly one path owns a live lease. The first full
 * frame activates the output. Blocks during setup, returns -1 with errno. */
int tunix_display_begin_mode(int scope, unsigned connector, const struct tunix_display_metadata*,
                             struct tunix_gpu_output* gpu, struct tunix_display_pool** pool,
                             struct tunix_pixel_output* linear);

/** Stop a failed preview after loss of its compositor. Signed display-srv
 * only. Success starts withdrawal. Wait for a new lease before routing input. */
int tunix_display_withdraw_desktop(int scope, uint64_t process);

#ifdef __cplusplus
}
#endif
