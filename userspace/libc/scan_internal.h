// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdarg.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
int __tunix_scan_stream(void*, int (*)(void*), void (*)(void*, int), const char*, va_list);
/* The wide reader returns -1 at EOF and -2 on an input error. Pushback
 * receives the original scalar even when numeric scanning matched ASCII. */
int __tunix_scan_wstream(void*, int (*)(void*), void (*)(void*, int), const wchar_t*, int, va_list);
int __tunix_scan_wstring(const wchar_t*, const wchar_t*, int, va_list);
long double __tunix_strtox(const char*, char**, int);
#ifdef __cplusplus
}
#endif
