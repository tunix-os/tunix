// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::user {
/** Per-exec placement. These classes influence the first-fit search only.
 * Neither address hints nor placement flags imply ownership or permissions.
 * A large reservation can always cross the boundary of a preferred area.
 */
enum class Arena : uint8_t {
    none,
    executable,
    interpreter,
    library,
    mapping,
    heap,
    stack,
    tls,
    shadow,
    jit,
    helper,
    count
};

struct UserLayout {
    struct Cursor {
        uintptr_t start = 0; ///< Preferred page in an independent ASLR window.
        uintptr_t next = 0;  ///< Lowest reusable address after a retirement.
    };

    Cursor cursors[unsigned(Arena::count)]{};
    uintptr_t stack_ceiling = 0; ///< Randomized independently of pthread stacks.
    bool seeded = false;         ///< True only for fresh Fortuna output or its fork copy.

    /// All updates after publication require the address-space topology writer.
    Cursor& operator[](Arena group) {
        return cursors[unsigned(group)];
    }

    /// Derive all starting points in a single Fortuna reservation.
    void initialize();
};
}
