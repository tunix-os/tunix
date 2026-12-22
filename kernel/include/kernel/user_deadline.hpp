// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/abi.h>

namespace kernel::user {
// UINT64_MAX is the wait queue's untimed sentinel, never a finite deadline.
constexpr bool wait_deadline(tunix_timespec value, uint64_t now, bool absolute,
                             uint64_t& deadline) {
    if (value.tv_sec < 0 || value.tv_nsec < 0 || value.tv_nsec >= 1000000000)
        return false;
    const auto base = absolute ? 0 : now;
    const auto ns = uint64_t(value.tv_nsec);
    if (base >= UINT64_MAX - ns ||
        uint64_t(value.tv_sec) > (UINT64_MAX - 1 - base - ns) / 1000000000)
        return false;
    deadline = base + uint64_t(value.tv_sec) * 1000000000 + ns;
    return true;
}
}
