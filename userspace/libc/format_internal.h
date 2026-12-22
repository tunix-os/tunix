// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdarg.h>

struct tunix_format_sink {
    void* context;
    int (*write)(void*, const char*, size_t);
    int error;
    int utf8; /* Snapshot of the caller's LC_CTYPE for wide conversions. */
};

/* Wide output counts wchar_t elements. Decode returns the number of input
 * bytes for one scalar, or -1 with errno set. The input is NUL-terminated. */
struct tunix_wformat_sink {
    void* context;
    int (*write)(void*, const wchar_t*, size_t);
    int (*decode)(void*, wchar_t*, const char*);
    /* Optional ASCII path for numeric output and padding. */
    int (*write_ascii)(void*, const char*, size_t);
};
#ifdef __cplusplus
extern "C" {
#endif
int __tunix_format(struct tunix_format_sink*, const char*, va_list);
int __tunix_wformat(struct tunix_wformat_sink*, const wchar_t*, va_list);
#ifdef __cplusplus
}
#endif
