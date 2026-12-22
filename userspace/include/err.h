// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * BSD diagnostic helpers. Preserve the failing errno across formatting;
 * err/errx terminate through normal exit handling, including stdio flushing. */
#pragma once
#include <stdarg.h>
#ifdef __cplusplus
extern "C" {
#endif
void vwarn(const char*, va_list);
void vwarnx(const char*, va_list);
void warn(const char*, ...);
void warnx(const char*, ...);
void verr(int, const char*, va_list) __attribute__((noreturn));
void verrx(int, const char*, va_list) __attribute__((noreturn));
void err(int, const char*, ...) __attribute__((noreturn));
void errx(int, const char*, ...) __attribute__((noreturn));
#ifdef __cplusplus
}
#endif
