// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

/** Check a packaged daemon's local account before dropping privilege.
 * A pre-existing login with the same name must not inherit the bus role.
 * This compares reservations only. It neither creates nor authorizes users.
 */
static inline int tunix_system_account_matches(const char* name, uint32_t uid, uint32_t gid) {
#define TU_CORE_ID(label, id)
#define TU_SYSTEM_ID(label, id, program) \
    if (!__builtin_strcmp(name, label))  \
        return uid == (id) && gid == (id);
#include <tunix/internal/account_ids.def>
#undef TU_SYSTEM_ID
#undef TU_CORE_ID
    return 0;
}
