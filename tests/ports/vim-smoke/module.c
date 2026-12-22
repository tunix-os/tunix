// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <string.h>

/* Loaded/unloaded by Vim's actual libcallnr() through the native ELF loader. */
long vim_test_length(char* value) {
    return (long)strlen(value) + 7;
}

#include <stdio.h>
#include <tunix/terminal_direct.h>

long vim_test_direct(long ignored) {
    (void)ignored;
    struct tunix_terminal_direct_stats stats;
    tunix_terminal_direct_statistics(&stats);
    printf("Vim direct requests=%llu completed=%llu reads=%llu waits=%llu\n",
           (unsigned long long)stats.requests, (unsigned long long)stats.completed,
           (unsigned long long)stats.read_deliveries, (unsigned long long)stats.waits);
    return (long)stats.completed;
}
