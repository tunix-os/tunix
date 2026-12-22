// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tunix::crypto {
/** Allocation-free incremental SHA-256. init before update; finish erases state. */
struct Sha256 {
    uint32_t state[8]{};
    uint64_t bytes = 0;
    uint8_t buffer[64]{};
    void init();
    void update(const void*, size_t);
    void finish(uint8_t output[32]);
};
}
