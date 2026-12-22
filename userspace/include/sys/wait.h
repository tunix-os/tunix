// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>

typedef enum { P_ALL = TU_P_ALL, P_PID = TU_P_PID, P_PGID = TU_P_PGID } idtype_t;

#ifdef __cplusplus
extern "C" {
#endif
int waitid(idtype_t, id_t, siginfo_t*, int);
#ifdef __cplusplus
}
#endif
