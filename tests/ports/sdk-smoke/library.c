// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <stdlib.h>

/* Allocation and errno must belong to the application's single shared libc. */
void* library_allocate(void) {
    return malloc(73);
}

int* library_errno(void) {
    return &errno;
}
