// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** The driver offers whole pixel pages from its reviewed DMA grant to an
 * authenticated renderer. No operating FD, physical address or IOVA is
 * transferred. The identity is useful only in the named process and image. */
#define TU_DISPLAY_SURFACE_IOCTL 0x54554403u
enum { TU_DISPLAY_OFFER = 1, TU_DISPLAY_WITHDRAW, TU_DISPLAY_ATTACH, TU_DISPLAY_DETACH,
       TU_DISPLAY_ALLOCATE, TU_DISPLAY_PRIVATE_ALLOCATE, TU_DISPLAY_PRIVATE_RELEASE };
/** PRIVATE_ALLOCATE takes peer=-1 and an aligned extent. Only the driver gets
 * a mapping. PRIVATE_RELEASE takes the same offset after fenced retirement. */
struct tunix_display_surface {
    uint32_t version, size, operation;
    int32_t peer;                  /* OFFER: accepted connection. Otherwise -1. */
    uint64_t offset, bytes;        /* OFFER/ALLOCATE: aligned extent in the GPU IOVA aperture. */
    uint64_t identity, address;    /* OFFER/ALLOCATE return identity; ALLOCATE and ATTACH return VA. */
};
#ifdef __cplusplus
extern "C" {
#endif
/** ATTACH obtains live pixel pages. DETACH relinquishes a still-live mapping
 * after local pointers have drained; the old address is then invalid. */
int tunix_display_mapping(struct tunix_display_surface*);
#ifdef __cplusplus
}
#endif
