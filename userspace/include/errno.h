#pragma once
#include <tunix.h>

/* Tunix reports unsupported operations with the POSIX ENOTSUP value. */
#define EOPNOTSUPP ENOTSUP
#define EWOULDBLOCK EAGAIN
#define EDOM TU_EDOM
