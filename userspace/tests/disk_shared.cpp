// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdint.h>

// Module TLS and constructor data must come from the disk-only DSO.
__thread int disk_tls = 31;
alignas(1u << 22) int disk_bias;

__attribute__((constructor)) static void setup() {
    disk_bias = 11;
    ++disk_tls;
}

extern "C" int disk_answer() {
    auto address = reinterpret_cast<uintptr_t>(&disk_bias);
    asm volatile("" : "+r"(address));
    if (address & ((1u << 22) - 1))
        return -1;
    return disk_tls + disk_bias;
}
