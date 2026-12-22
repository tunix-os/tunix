// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
/* Opt-in read-only BSD source-port subset; numeric MIBs are not implemented. */
#ifdef __cplusplus
extern "C" {
#endif
int sysctlbyname(const char*, void*, size_t*, const void*, size_t);
#ifdef __cplusplus
}
#endif
