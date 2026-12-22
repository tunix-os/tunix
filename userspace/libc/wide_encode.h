// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>

/* The destination has room for four bytes. Return -1 for invalid scalars or
 * characters the selected encoding cannot represent. */
static inline int tunix_encode_scalar(char* output, unsigned scalar, int utf8) {
    if (scalar < 0x80) {
        *output = (char)scalar;
        return 1;
    }
    if (!utf8 || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) {
        errno = EILSEQ;
        return -1;
    }
    const unsigned count = scalar < 0x800 ? 2 : scalar < 0x10000 ? 3 : 4;
    for (unsigned i = count - 1; i; --i) {
        output[i] = (char)(0x80 | (scalar & 63));
        scalar >>= 6;
    }
    output[0] = (char)((0xffu << (8 - count)) | scalar);
    return (int)count;
}
