// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <tunix/user_service.h>

/** ADD/MODIFY with supplementary groups. Request.purpose holds the byte
 * length of a comma-separated list of names or decimal GIDs, excluding NUL.
 * Nonempty lists carry one page-rounded, write-sealed shared memory object.
 * Zero length replaces memberships with the empty set, without a descriptor. */
enum tunix_group_edit {
    TU_GROUPS_SET = 1024,
    TU_GROUPS_APPEND = 2048, ///< MODIFY only, in combination with SET.
    TU_GROUPS_REMOVE = 4096  ///< MODIFY only, in combination with SET.
};
