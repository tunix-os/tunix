// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/* Native LP64 integer limits. Resource/path limits belong to their APIs. */
#define MB_LEN_MAX 1
/* POSIX minimum guarantees, distinct from native sysconf/pathconf limits. */
#include <tunix/exec_limits.h>
#include <tunix/credential_limits.h>
#define ARG_MAX TU_ARG_MIN
#define NGROUPS_MAX TU_NGROUPS_MAX
#define _POSIX_ARG_MAX 4096
#define _POSIX_OPEN_MAX 20
#define _POSIX_PIPE_BUF 512
/* Atomic pipe-write granule, enforced by the kernel pipe transport. */
#define PIPE_BUF 4096
#define HOST_NAME_MAX 64
#define CHAR_BIT __CHAR_BIT__
#define SCHAR_MAX __SCHAR_MAX__
#define SCHAR_MIN (-SCHAR_MAX - 1)
#define UCHAR_MAX (SCHAR_MAX * 2 + 1)
#ifdef __CHAR_UNSIGNED__
#define CHAR_MIN 0
#define CHAR_MAX UCHAR_MAX
#else
#define CHAR_MIN SCHAR_MIN
#define CHAR_MAX SCHAR_MAX
#endif
#define SHRT_MAX __SHRT_MAX__
#define SHRT_MIN (-SHRT_MAX - 1)
#define USHRT_MAX (SHRT_MAX * 2 + 1)
#define INT_MAX __INT_MAX__
#define INT_MIN (-INT_MAX - 1)
#define UINT_MAX (INT_MAX * 2U + 1U)
#define LONG_MAX __LONG_MAX__
#define SSIZE_MAX LONG_MAX
#define LONG_MIN (-LONG_MAX - 1L)
#define ULONG_MAX (LONG_MAX * 2UL + 1UL)
#define LLONG_MAX __LONG_LONG_MAX__
#define LLONG_MIN (-LLONG_MAX - 1LL)
#define ULLONG_MAX (LLONG_MAX * 2ULL + 1ULL)

/* Supported POSIX positional formatted-output arguments. */
#define NL_ARGMAX 9

/* Native filesystem ABI bounds. */
#define PATH_MAX 4096
#define NAME_MAX 255

#define RE_DUP_MAX 255
#define CHARCLASS_NAME_MAX 14

/* Native scatter/gather bound; _SC_IOV_MAX reports the same value. */
#define IOV_MAX 1024
