// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace kernel::x86 {
// Nonoverlapping, valid kernel RAM only; never MMIO or unchecked user pointers.
// Both instruction sequences are baseline-safe. ERMS/FSRM select tuning only.
inline void copy_ram_policy(void* destination, const void* source, size_t bytes, bool erms,
                            bool fsrm) {
    if (fsrm || (erms && bytes >= 256)) {
        asm volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(bytes) : : "memory");
        return;
    }
    size_t words = bytes / 8;
    asm volatile("rep movsq" : "+D"(destination), "+S"(source), "+c"(words) : : "memory");
    bytes %= 8;
    asm volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(bytes) : : "memory");
}

void copy_ram(void* destination, const void* source, size_t bytes);
}
