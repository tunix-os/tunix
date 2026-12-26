// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Fixed signed public-observation bridge and opt-in namespace factory.
 * The scope authorizes a reviewed private view, not arbitrary mounts, providers
 * or private process metadata. Restart does not retarget old open descriptions.
 * @see [Compatibility view scope and lifetime](observation-compatibility.md)
 */
#pragma once
#include <stdint.h>

/* Optional signed public-observation provider. Instance/request IDs identify
 * work only; role identity and the delegated connection directory authorize it.
 */
enum { TU_COMPAT_ENROLL, TU_COMPAT_FETCH, TU_COMPAT_REPLY };

enum {
    TU_COMPAT_CPUINFO = 1,
    TU_COMPAT_STAT,
    TU_COMPAT_UPTIME,
    TU_COMPAT_OSTYPE,
    TU_COMPAT_CPU_ONLINE,
    TU_COMPAT_CPU_PRESENT,
    TU_COMPAT_MEMINFO
};

struct tunix_compat_request {
    uint64_t instance, request;
    uint32_t key, reserved;
};

struct tunix_compat_reply {
    uint64_t instance, request, data, bytes;
    int32_t error;
    uint32_t reserved;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_compat_request) == 24);
static_assert(sizeof(tunix_compat_reply) == 40);
extern "C" {
#endif
int tunix_namespace_compat(int scope);
int tunix_compat_control(unsigned operation, void* request);
#ifdef __cplusplus
}
#endif
