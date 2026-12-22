// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

#ifdef __cplusplus
extern "C" {
#endif
/** Transfer descriptor ownership on success; failure leaves it with the caller.
 * Keeps descriptor flags and the original mount view. Native STAT/READDIR rights
 * must permit type validation and enumeration. */
DIR* fdopendir(int);
/** Caller owns the vector and each copied entry; release each with free(). */
int scandir(const char*, struct dirent***, int (*)(const struct dirent*),
            int (*)(const struct dirent**, const struct dirent**));
int alphasort(const struct dirent**, const struct dirent**);
#ifdef __cplusplus
}
#endif
