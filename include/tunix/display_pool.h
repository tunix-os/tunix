// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/display_layout.h>

/** Optional pool session. Setup returns two messages containing the provider
 * incarnation and one directional-event FD each (client writes first).
 * A grow request allocates one process-bound source and returns a v7 linear
 * offer and its read-only release-event FD. Indices start at zero and never
 * change during the session. With POOL_AVAILABLE and no LINEAR_AVAILABLE,
 * software clients must use pooled sources. A fixed-pointer client can stage
 * its drawing in private memory and copy into a released source.
 * Allocation failures consume no index. */
#define TU_DISPLAY_POOL_AVAILABLE 128u
#define TU_DISPLAY_POOL_SESSION 8u
struct tunix_display_pool_request {
    uint64_t version, index;
};

/** The group submit page begins with a directional event. Store the source
 * index at this offset before publishing the next group sequence. The group
 * reply event acknowledges consumption of the command slot. Each source has
 * its own release event and a private sequence starting at one. Acknowledging
 * submission alone does not permit writes through a source alias.
 *
 * The source command area ends with 128 bytes for the client's release wait
 * ticket. Damage records occupy the space between the command and that tail.
 * Closing the control socket retires the whole pool. */
#define TU_DISPLAY_POOL_INDEX_OFFSET 128u
#define TU_DISPLAY_POOL_EVENT_BYTES 128u
