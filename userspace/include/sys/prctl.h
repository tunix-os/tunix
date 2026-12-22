// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/vm.h>
#include <tunix.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { PR_SET_NO_NEW_PRIVS = TU_PR_SET_NO_NEW_PRIVS, PR_GET_NO_NEW_PRIVS = TU_PR_GET_NO_NEW_PRIVS };

#define PR_SET_THP_DISABLE TU_PR_SET_THP_DISABLE
#define PR_GET_THP_DISABLE TU_PR_GET_THP_DISABLE
#define PR_THP_DISABLE_EXCEPT_ADVISED TU_PR_THP_DISABLE_EXCEPT_ADVISED
int prctl(int, ...);
#ifdef __cplusplus
}
#endif
