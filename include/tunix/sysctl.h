// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TUNIX_SYSCTL_VERSION 1u

enum tunix_sysctl_operation { TU_SYSCTL_READ = 1, TU_SYSCTL_WRITE = 2, TU_SYSCTL_NEXT = 3 };

enum { TU_SYSCTL_WRITABLE = 1, TU_SYSCTL_GLOBAL = 2 };

/** Typed native runtime control. Names select settings, never authority.
 * NEXT uses cursor=0 initially; each result advances cursor. ENOENT ends the list.
 * WRITE optionally compares generation (zero means unconditional). Bounds are
 * inclusive; units and defaults are explicit. A failed copyout after WRITE may
 * have committed: read back before retrying. No implicit disk persistence.
 */
struct tunix_sysctl_request {
    uint32_t version, bytes, operation, flags;
    uint64_t cursor, generation, value, minimum, maximum, initial;
    char name[64], unit[16];
    uint64_t reserved[2];
};
#ifdef __cplusplus
static_assert(sizeof(tunix_sysctl_request) == 160);
extern "C" {
#endif
int tunix_sysctl(struct tunix_sysctl_request*);
#ifdef __cplusplus
}
#endif
