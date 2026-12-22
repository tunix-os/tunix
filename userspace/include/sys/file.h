// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>

#define LOCK_SH TU_LOCK_SH
#define LOCK_EX TU_LOCK_EX
#define LOCK_NB TU_LOCK_NB
#define LOCK_UN TU_LOCK_UN

#ifdef __cplusplus
extern "C" {
#endif
/** Advisory whole-file lock that follows the open file description. */
int flock(int fd, int operation);
#ifdef __cplusplus
}
#endif
