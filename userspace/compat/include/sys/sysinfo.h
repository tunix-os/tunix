// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
/* Opt-in GNU source-port subset. No Linux struct sysinfo ABI is provided. */
#ifdef __cplusplus
extern "C" {
#endif
int get_nprocs(void);
#ifdef __cplusplus
}
#endif
