// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::detail {
// Kernel policy shared only with collision tests, not a stable userspace ABI.
// Mix the entire key: cache-line/page-aligned objects must not funnel into one
// bucket. Space contributes independently, so tests can construct real address
// collisions without exposing a kernel pointer. This is not a cryptographic hash.
constexpr unsigned futex_hash(uint64_t value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ull;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebull;
    value ^= value >> 31;
    return unsigned(value & 63);
}

constexpr unsigned futex_bucket(uintptr_t space, uintptr_t address) {
    return futex_hash(space >> 4) ^ futex_hash(address >> 2);
}
}
