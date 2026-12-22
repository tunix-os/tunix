// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_metadata.h>
#ifdef __cplusplus
extern "C" {
#endif

/** Publish damage on the software presentation lane. On success the caller
 * relinquishes writes through every alias until reclaim succeeds. A sequence
 * identifies one submission within this serialized output lease. */
int tunix_display_submit(struct tunix_pixel_output*, const struct tunix_display_damage*,
                         size_t count, uint64_t* sequence);

/** Wait for the provider's last read of this submission. Successful reclaim
 * permits drawing again. The release fence conveys no scanout timestamp. */
int tunix_display_reclaim(struct tunix_pixel_output*, uint64_t sequence);

/** One output session. The allocator may grow it while earlier sources are
 * displayed. The caller serializes operations on the session. */
struct tunix_display_pool;
struct tunix_display_source;
int tunix_display_pool_begin(int scope, unsigned connector, struct tunix_display_metadata*,
                             struct tunix_display_pool**);
/** Allocate a stable process-bound source. The returned pitch is in bytes.
 * The mapping and source identity remain valid until pool teardown. */
int tunix_display_pool_grow(struct tunix_display_pool*, struct tunix_display_source**,
                            uint32_t** pixels, uint32_t* stride);
int tunix_display_source_submit(struct tunix_display_source*, const struct tunix_display_damage*,
                                size_t count);
/** Wait for command acceptance. The old and new sources have independent
 * release fences. Only a released source can be acquired for drawing. */
int tunix_display_pool_accept(struct tunix_display_pool*);
/** Acquire-load the provider's release fence. Returns one if writable, zero
 * if still busy, or -1 on error. Polling readiness alone cannot detect death. */
int tunix_display_source_ready(struct tunix_display_source*);
/** Probe the existing session for peer closure without consuming control messages. */
int tunix_display_pool_connected(struct tunix_display_pool*);
int tunix_display_pool_end(struct tunix_display_pool*);

#ifdef __cplusplus
}
#endif
