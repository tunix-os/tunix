// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <netinet/in.h>
#ifdef __cplusplus
extern "C" {
#endif
/** Strict numeric conversion: 1 success, 0 malformed, -1 unsupported family. */
int inet_pton(int, const char*, void*);
/** Destination is unchanged on failure; size includes the terminating NUL. */
const char* inet_ntop(int, const void*, char*, socklen_t);
/** Legacy BSD numeric forms; prefer inet_pton for untrusted input. */
int inet_aton(const char*, struct in_addr*);
in_addr_t inet_addr(const char*);
/** Thread-local buffer, overwritten by this thread's next inet_ntoa call. */
char* inet_ntoa(struct in_addr);
#ifdef __cplusplus
}
#endif
