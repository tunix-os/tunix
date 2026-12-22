// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>
#define GRND_NONBLOCK 1
#define GRND_RANDOM 2 /* Same seeded generator; retained for source compatibility. */
#ifdef __cplusplus
extern "C" {
#endif
/** Blocks until seeded unless NONBLOCK; flags outside this set are rejected. */
ssize_t getrandom(void*, size_t, unsigned);
/** At most 256 bytes, exact success (0) or failure (-1). */
int getentropy(void*, size_t);
#ifdef __cplusplus
}
#endif
