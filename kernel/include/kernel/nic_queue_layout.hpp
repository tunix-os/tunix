// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::ipc::nic_layout {
/** Each backing object contains pages written by exactly one peer. Mapping
 * aliases or growth within that object must never reach the other peer's writable
 * fields. Grouping by access owner preserves this boundary while reducing six
 * backing objects to two; all six published component VAs remain unchanged ABI. */
constexpr bool network_writes(unsigned component) {
    return component == 0 || component == 1 || component == 5;
}

constexpr unsigned object(unsigned component) {
    return network_writes(component) ? 0 : 1;
}

constexpr size_t records(unsigned entries) {
    return (size_t(entries) * 64 + 4095) & ~size_t(4095);
}

constexpr size_t extent(unsigned entries, unsigned component) {
    return component == 0 || component == 3 ? records(entries) : 4096;
}

constexpr size_t bytes(unsigned entries) {
    return records(entries) + 8192;
}

constexpr size_t offset(unsigned entries, unsigned component) {
    switch (component) {
    case 0:
    case 2:
        return 0;
    case 1:
        return records(entries);
    case 3:
        return 4096;
    case 4:
    case 5:
        return records(entries) + 4096;
    default:
        return SIZE_MAX;
    }
}
}
