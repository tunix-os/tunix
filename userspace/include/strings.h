// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <locale.h>
#ifdef __cplusplus
extern "C" {
#endif
void bcopy(const void*, void*, size_t);
void bzero(void*, size_t);
int strcasecmp(const char*, const char*);
int strncasecmp(const char*, const char*, size_t);
int strcasecmp_l(const char*, const char*, locale_t);
int strncasecmp_l(const char*, const char*, size_t, locale_t);
#ifdef __cplusplus
}
#endif
