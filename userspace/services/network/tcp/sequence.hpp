// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace network::tcp {
/** TCP sequence numbers are modular, not ordinary unsigned counters. Every
 * live window/range must span less than half the sequence space. Exactly half
 * a cycle is deliberately unordered, rather than relying on a signed cast.
 * Callers must validate received ACKs against their retained send interval. */
constexpr uint32_t half_space = uint32_t(1) << 31;

constexpr bool before(uint32_t a, uint32_t b) {
    const uint32_t distance = b - a;
    return distance && distance < half_space;
}

constexpr bool after(uint32_t a, uint32_t b) {
    return before(b, a);
}

constexpr bool before_equal(uint32_t a, uint32_t b) {
    return a == b || before(a, b);
}

constexpr bool after_equal(uint32_t a, uint32_t b) {
    return a == b || after(a, b);
}

/// Closed interval for cumulative ACK validation, including the current UNA.
constexpr bool between(uint32_t value, uint32_t first, uint32_t last) {
    return uint32_t(last - first) < half_space && uint32_t(value - first) <= uint32_t(last - first);
}

/// Half-open nonzero receive window. Zero-window probes need state-specific handling.
constexpr bool in_window(uint32_t value, uint32_t first, uint32_t size) {
    return size < half_space && uint32_t(value - first) < size;
}
}
