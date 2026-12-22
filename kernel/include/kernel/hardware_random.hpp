// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::random {
/// CPUID must qualify RDSEED (seed=true) or RDRAND before entry.
/// Carry is the success signal. Never substitute a timer for unavailable entropy.
inline bool hardware_word(bool seed, uint64_t& value) {
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        unsigned char success;
        if (seed)
            asm volatile("rdseed %0; setc %1" : "=r"(value), "=qm"(success) : : "cc");
        else
            asm volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(success) : : "cc");
        if (success)
            return true;
        asm volatile("pause");
    }
    value = 0;
    return false;
}
}
