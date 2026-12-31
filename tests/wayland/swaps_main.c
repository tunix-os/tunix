// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "latency_load.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    bool translucent = false;
    uint64_t seconds = 2;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--translucent")) {
            translucent = true;
        } else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
            const char* value = argv[++i];
            char* end;
            errno = 0;
            seconds = strtoull(value, &end, 10);
            if (*value < '0' || *value > '9' || *end || errno || !seconds ||
                seconds > UINT64_MAX / 1000000000)
                goto usage;
        } else {
            goto usage;
        }
    }
    return swap_workload(-1, NULL, NULL, translucent, seconds * 1000000000);

usage:
    fprintf(stderr, "Usage: wayland-swaps [--translucent] [--seconds N]\n");
    return 2;
}
