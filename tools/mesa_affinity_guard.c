// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Keep Mesa's host-side L3 placement policy from overriding benchmark pins.
// Build as an LD_PRELOAD library for the QEMU benchmark process only.
// Host tools set vCPU and helper affinity from outside that process.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>

int pthread_setaffinity_np(pthread_t thread, size_t bytes, const cpu_set_t* mask) {
    Dl_info caller;
    if (dladdr(__builtin_return_address(0), &caller) && caller.dli_fname) {
        const char* name = strrchr(caller.dli_fname, '/');
        name = name ? name + 1 : caller.dli_fname;
        if (strstr(name, "libgallium") || strstr(name, "radeonsi_dri"))
            return EPERM;
    }

    int (*set_affinity)(pthread_t, size_t, const cpu_set_t*) =
        dlsym(RTLD_NEXT, "pthread_setaffinity_np");
    return set_affinity ? set_affinity(thread, bytes, mask) : ENOSYS;
}
