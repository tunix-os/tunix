// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <stdlib.h>

static __thread int counter = 17;
static int initialized;
static int* exit_count;

static void count_exit(void) {
    ++*exit_count;
}

int plugin_register_exit(int* count) {
    exit_count = count;
    return atexit(count_exit);
}

__attribute__((constructor)) static void initialize(void) {
    initialized = 1;
}

int plugin_value(void) {
    return initialized ? counter++ : -1;
}

int* plugin_errno(void) {
    return &errno;
}

/* Large enough that copying the entire image cannot masquerade as lazy loading.
 * Touch two distant clean pages and two BSS pages, leaving the middle absent. */
static const unsigned char pages[256 * 4096] __attribute__((aligned(4096))) = {
    [0] = 0x12,
    [255 * 4096] = 0x34,
};
static volatile unsigned char zeroes[32 * 4096] __attribute__((aligned(4096)));

int plugin_page(unsigned index) {
    return index < 256 ? ((const volatile unsigned char*)pages)[index * 4096] : -1;
}

int plugin_bss(int value) {
    if (value >= 0)
        zeroes[0] = (unsigned char)value;
    return zeroes[0] + zeroes[sizeof(zeroes) - 1];
}
