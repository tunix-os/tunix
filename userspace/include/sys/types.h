// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
/** Historical BSD byte-address type used by portable mmap clients. */
typedef char* caddr_t;
/** BSD integer spellings used by portable networking libraries. */
typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned int uint;
typedef unsigned long u_long;
typedef int64_t blkcnt_t;
typedef int64_t blksize_t;
typedef unsigned useconds_t;
typedef int64_t suseconds_t;
typedef uint32_t id_t;
