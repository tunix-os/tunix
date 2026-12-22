// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <endian.h>

/* Compiled with target headers, executed on the same-endian host: no syscalls. */
int main(void) {
    unsigned calls = 0;
    if (bswap_16(0x1234) != 0x3412)
        return 1;
    if (bswap_32(0x12345678) != 0x78563412)
        return 2;
    if (bswap_64(UINT64_C(0x0123456789abcdef)) != UINT64_C(0xefcdab8967452301))
        return 3;
    if (be64toh(htobe64(UINT64_C(0xfedcba9876543210))) != UINT64_C(0xfedcba9876543210))
        return 4;
    if (le32toh(htole32(0xffffffff)) != UINT32_MAX)
        return 5;
    (void)htobe32(++calls);
    (void)htole32(++calls);
    return calls != 2;
}
