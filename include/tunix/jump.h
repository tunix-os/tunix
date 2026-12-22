// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#define TU_ARCH_JUMP 0x5104
#define TU_JUMP_MASK 1

#ifndef __ASSEMBLER__
#include <stdint.h>

/* Native x86-64 nonlocal continuation, also consumed by libc/jump.S.
 * SSP and RSP describe the caller after setjmp returns. This is not an
 * authenticated capability: the caller must preserve a live same-thread buffer. */
struct tunix_jump {
    uint64_t rbx, rbp, r12, r13, r14, r15;
    uint64_t rsp, rip, ssp;
    uint64_t mask, flags;
};
#endif
