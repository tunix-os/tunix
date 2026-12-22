// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

#define TU_ARG_MIN (32u * 4096u)
#define TU_ARG_STR_MAX (32u * 4096u)
#define TU_ARG_MAX (6u * 1024u * 1024u)

/** Combined argv/envp strings (including NULs) and non-null pointer slots. */
static inline uint64_t tunix_exec_arguments_limit(uint64_t stack_bytes) {
    const uint64_t quarter = stack_bytes / 4;
    if (quarter < TU_ARG_MIN)
        return TU_ARG_MIN;
    return quarter < TU_ARG_MAX ? quarter : TU_ARG_MAX;
}
