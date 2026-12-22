// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <string.h>

/* Each initialized pointer produces a real R_X86_64_RELATIVE entry. The
 * table exceeds 1 MiB, independently of the image's code or debug size. */
static int target;
static int* volatile relocated[44000] = {[0 ... 43999] = &target};

int main(void) {
    char out[4];
    void* (*volatile copy)(void*, const void*, size_t) = mempcpy;
    if (relocated[0] != &target || relocated[43999] != &target ||
        copy(out, "gcc", sizeof(out)) != out + sizeof(out) || strcmp(out, "gcc"))
        return 1;
    puts("SDK large static relocation table and IFUNC passed");
    return 0;
}
