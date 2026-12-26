// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// GNU ABI for the same render-only winsys as the native Mesa port. Driver
// lookup stays in the kernel. The data plane uses ordinary sockets and mmap.
#define _GNU_SOURCE
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <tunix/linux_loader.h>
#include <tunix/render_allocation.h>
#include <tunix/render_selection.h>

static _Thread_local uint64_t selected;

uint64_t tunix_render_select(uint64_t provider) {
    uint64_t old = selected;
    selected = provider;
    return old;
}

uint64_t tunix_render_selected(void) {
    return selected;
}

int tunix_service_connect(int scope, const char* endpoint, int flags) {
    if (scope != TU_RENDER_SCOPE) {
        errno = EPERM;
        return -1;
    }
    return syscall(SYS_arch_prctl, TU_LX_RENDER_V1, endpoint, flags);
}
