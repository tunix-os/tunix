// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace tunix::virtio {
inline constexpr unsigned split_maximum_depth = 32768;

constexpr bool valid_depth(unsigned depth) {
    return depth && depth <= split_maximum_depth && !(depth & (depth - 1));
}

constexpr size_t align(size_t bytes, size_t alignment) {
    return (bytes + alignment - 1) & ~(alignment - 1);
}

/** Modern split ring geometry shared by the kernel and its signed driver.
 * Offsets are in DMA bytes. The event words remain reserved even when the
 * event-index feature is absent.
 */
struct RingLayout {
    size_t available = 0, used = 0, bytes = 0;

    static constexpr RingLayout for_depth(unsigned depth) {
        if (!valid_depth(depth))
            return {};
        const size_t available = 16 * depth;
        const size_t used = align(available + 6 + 2 * depth, 4);
        return {available, used, used + 6 + 8 * depth};
    }
};
}
