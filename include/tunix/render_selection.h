// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/** Temporarily select an exact render incarnation for synchronous EGL setup
 * on the calling thread. Restore the returned selection when setup returns.
 * Zero requests normal standalone render discovery. */
uint64_t tunix_render_select(uint64_t provider);
uint64_t tunix_render_selected(void);
#ifdef __cplusplus
}
#endif
