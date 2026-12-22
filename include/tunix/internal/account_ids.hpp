// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::accounts {

/// Allocation boundaries apply independently to UIDs and GIDs. Imported
/// records and existing file ownership retain their original numeric values.
inline constexpr uint32_t system_min = 100;
inline constexpr uint32_t login_min = 1000;

namespace core {
#define TU_CORE_ID(name, id) inline constexpr uint32_t name = id;
#define TU_SYSTEM_ID(name, id, path)
#include <tunix/internal/account_ids.def>
#undef TU_SYSTEM_ID
#undef TU_CORE_ID
} // namespace core

/// The fixed UID and matching primary GID of a provisioned account.
struct FixedIdentity {
    char name[33]; ///< Same name bound as the native account records.
    uint32_t id;
    const char* executable; ///< Null for core identities, otherwise the package's presence probe.
};

inline constexpr FixedIdentity fixed_identities[]{
#define TU_CORE_ID(name, id) {#name, id, nullptr},
#define TU_SYSTEM_ID(name, id, path) {name, id, path},
#include <tunix/internal/account_ids.def>
#undef TU_SYSTEM_ID
#undef TU_CORE_ID
};

// Catch accidental collisions, including conditional rows omitted from
// minimal images. Sorted numbers can have gaps left by retired identities.
static_assert([] {
    for (unsigned i = 0; i < sizeof(fixed_identities) / sizeof(*fixed_identities); ++i) {
        const auto& row = fixed_identities[i];
        if (row.id >= login_min || (row.id >= system_min) != (row.executable != nullptr) ||
            (i && row.id <= fixed_identities[i - 1].id))
            return false;
        for (unsigned before = 0; before < i; ++before)
            if (!__builtin_strcmp(row.name, fixed_identities[before].name))
                return false;
    }
    return core::root == 0 && fixed_identities[0].id == core::root;
}());

} // namespace tunix::accounts
