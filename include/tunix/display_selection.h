// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Local libc selector for the first usable output in the authorized provider's
 * current inventory. The wire always carries the resolved connector index. */
#define TU_DISPLAY_CONNECTED_OUTPUT UINT32_MAX

/** Controlled launch. Init supplies GPU directory FDs in seat preference order.
 * The new policy image receives lookup/redelegation for each live incarnation.
 * Descriptor zero is the first candidate. Further candidates start at three. */
#define TU_SERVICE_START_DISPLAY_CANDIDATES 28u
#ifdef __cplusplus
extern "C" {
#endif
int tunix_start_display_candidates(const int32_t* scopes, uint32_t count);
/** Check for a usable connected output without acquiring a scanout lease. */
int tunix_display_probe(int scope);
/** Select the bootstrap connector for all delegated consumers of this incarnation. */
int tunix_display_bind_seat(int scope);
/** Return the selected inventory flags after a successful bootstrap nomination. */
int tunix_display_bind_seat_features(int scope, uint32_t* flags);
#ifdef __cplusplus
}
#endif
