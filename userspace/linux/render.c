// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// GNU ABI for the same render-only winsys as the native Mesa port. Driver
// lookup stays in the kernel. The data plane uses ordinary sockets and mmap.
#define _GNU_SOURCE
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <tunix/display_surface.h>
#include <tunix/linux_loader.h>
#include <tunix/render_allocation.h>
#include <tunix/render_selection.h>

int tunix_service_connect(int scope, const char* endpoint, int flags) {
    if (scope != TU_RENDER_SCOPE) {
        errno = EPERM;
        return -1;
    }
    return syscall(SYS_arch_prctl, TU_LX_RENDER_V1, endpoint, flags);
}

int tunix_display_mapping(struct tunix_display_surface* request) {
    return syscall(SYS_arch_prctl, TU_LX_RENDER_MAPPING_V1, request);
}
