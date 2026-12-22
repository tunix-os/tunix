// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

/* FS:0 and FS:8 remain compatible with the bootstrap loader and raw clone.
 * Raw clone promises only this prefix; it need not supply a full libc TCB.
 * libc uses reserved as a registry-slot hint, validated before any full-TCB read. */
struct tunix_tcb_prefix {
    uintptr_t self;
    int32_t error;
    uint32_t reserved;
};
#ifdef __cplusplus
static_assert(offsetof(tunix_tcb_prefix, self) == 0);
static_assert(offsetof(tunix_tcb_prefix, error) == 8);
static_assert(sizeof(tunix_tcb_prefix) == 16);
#endif
