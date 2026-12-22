// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

/* Public errno names are preprocessor constants as POSIX requires. Values
 * mirror tunix_errno; compile-time ABI checks live in the native Vim fixture. */
#define EPERM 1
#define ENOENT 2
#define ESRCH 3
#define EINTR 4
#define EIO 5
#define ENXIO 6
#define EEXIST 17
#define ETXTBSY 26
#define EFBIG 27
#define EMLINK 31
#define EIDRM 43
#define ENOMSG 42
#define E2BIG 7
#define ENOEXEC 8
#define EBADF 9
#define ECHILD 10
#define EAGAIN 11
#define ENOMEM 12
#define EACCES 13
#define EFAULT 14
#define ENOTBLK 15
#define EBUSY 16
#define EXDEV 18
#define ENOTEMPTY 39
#define ENODEV 19
#define ENOTDIR 20
#define EISDIR 21
#define EINVAL 22
#define EMFILE 24
#define ENOTTY 25
#define ESPIPE 29
#define EPIPE 32
#define EDOM 33
#define EMSGSIZE 90
#define ENOTSOCK 88
#define ENOPROTOOPT 92
#define EPROTOTYPE 91
#define ENETDOWN 100
#define ENETRESET 102
#define ECONNABORTED 103
#define EPROTONOSUPPORT 93
#define EAFNOSUPPORT 97
#define EADDRINUSE 98
#define ENOBUFS 105
#define EADDRNOTAVAIL 99
#define ENETUNREACH 101
#define EHOSTUNREACH 113
#define EPROTO 71
#define ENOTCONN 107
#define ECONNRESET 104
#define EISCONN 106
#define EINPROGRESS 115
#define EDESTADDRREQ 89
#define ENOSPC 28
#define ECONNREFUSED 111
#define ENFILE 23
#define EROFS 30
#define EDEADLK 35
#define ENOLCK 37
#define ERANGE 34
#define EILSEQ 84
#define ENOSYS 38
#define ENOTSUP 95
#define EOVERFLOW 75
#define ENAMETOOLONG 36
#define ELOOP 40
#define ETIMEDOUT 110
#define EALREADY 114
#define ESTALE 116
#define EBADR 53
#define ENODATA 61
#define ECANCELED 125
#define EOWNERDEAD 130
#define ENOTRECOVERABLE 131

#define EOPNOTSUPP ENOTSUP
#define EWOULDBLOCK EAGAIN
