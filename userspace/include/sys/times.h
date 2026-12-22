// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

struct tms {
    clock_t tms_utime, tms_stime, tms_cutime, tms_cstime;
};
#ifdef __cplusplus
extern "C" {
#endif
clock_t times(struct tms*);
#ifdef __cplusplus
}
#endif
