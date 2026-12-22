// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
/* Tunix devfs encodes each component in a full 32-bit half. */
static inline unsigned major(uint64_t device) { return (unsigned)(device >> 32); }
static inline unsigned minor(uint64_t device) { return (unsigned)device; }
static inline uint64_t makedev(unsigned maj, unsigned min) {
    return ((uint64_t)maj << 32) | min;
}
