// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::sched {

/// Immutable IDs from the user, login, application and job levels below boot.
struct WorkloadPath {
    static constexpr unsigned levels = 4;
    uint64_t ids[levels]{};
    uint32_t weights[levels]{}; ///< Immutable proxy weights. Zero means normal.
};

}
