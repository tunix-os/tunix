// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>

struct utimbuf {
    time_t actime;  ///< Last access time, seconds since the UTC epoch.
    time_t modtime; ///< Last modification time, seconds since the UTC epoch.
};

#ifdef __cplusplus
extern "C" {
#endif
int utime(const char*, const struct utimbuf*);
#ifdef __cplusplus
}
#endif
