// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TUNIX_INTEL_DISPLAY_H
#define TUNIX_INTEL_DISPLAY_H
#include <stdint.h>

#define TUNIX_INTEL_DISPLAY_IOCTL 0x54554749u
#define TUNIX_INTEL_DISPLAY_VERSION 2u
#define TUNIX_INTEL_EDID_IOCTL 0x54554745u
#define TUNIX_INTEL_EDID_VERSION 1u
#define TUNIX_INTEL_MODE_IOCTL 0x5455474du
#define TUNIX_INTEL_MODE_VERSION 1u

enum {
    TU_INTEL_DISPLAY_INFO = 1,
    TU_INTEL_DISPLAY_BIND,
    TU_INTEL_DISPLAY_RELEASE,
    TU_INTEL_DISPLAY_ARM,
    TU_INTEL_DISPLAY_RESTORE,
    TU_INTEL_DISPLAY_STAGING,
    TU_INTEL_DISPLAY_ARM_DIRTY,
};

/** STAGING is a CPU-only allocation with the BIND result layout. The driver
 * can offer it via TU_DISPLAY_SURFACE_IOCTL. For an Intel OFFER use the staging
 * identity as offset and pass the connected peer FD and exact staging size.
 * RELEASE withdraws the offer before returning its pages.
 *
 * Private contract for a process-bound Intel display descriptor. Initialize
 * unused fields to zero. INFO returns the inherited framebuffer byte count
 * and the size of the GGTT address space in offset. BIND takes page-aligned
 * bytes, then returns a binding identity, CPU address and GGTT offset.
 * RELEASE takes an identity. It requires the binding to be idle.
 * ARM flushes the entire active image. ARM_DIRTY takes the binding identity
 * and a bounding byte range (offset, bytes) of all CPU writes since that
 * binding was last flushed. A zero-length range must have zero offset.
 * A driver that understates damage can display stale pixels in its own
 * surface. Neither operation changes the binding or its DMA authority.
 */
struct tunix_intel_display {
    uint32_t version, size, operation, reserved;
    uint64_t bytes, identity, address, offset;
    uint32_t width, height, pitch;
    /** INFO. Zero refresh means the active timing could not be verified. */
    uint32_t refresh_mhz;
};
/** Read one checksummed E-DDC block from the inherited output. Read block zero
 * first to obtain the extension count. The block field is an E-EDID ordinal,
 * including zero for the base block. */
struct tunix_intel_edid {
    uint32_t version, size, block, reserved;
    uint8_t data[128];
};
enum {
    TU_INTEL_MODE_CHECK = 1,
    TU_INTEL_MODE_SET,
    TU_INTEL_MODE_SET_FIRMWARE,
    TU_INTEL_MODE_GET_FIRMWARE,
};
enum { TU_INTEL_MODE_PHSYNC = 1u, TU_INTEL_MODE_PVSYNC = 2u };
/** A complete progressive 8-bpc RGB timing. CHECK computes the aligned pitch
 * without changing scanout. SET requires an idle BIND identity large enough
 * for the returned pitch times height. SET_FIRMWARE takes only the binding
 * identity and installs it at the saved firmware timing. The plane register
 * sequence is kernel-owned. GET_FIRMWARE requires zero request fields
 * beyond the record header and returns the exact inherited timing. */
struct tunix_intel_mode {
    uint32_t version, size, operation, flags;
    uint64_t identity;
    uint32_t clock_khz, pitch;
    uint32_t width, hsync_start, hsync_end, htotal;
    uint32_t height, vsync_start, vsync_end, vtotal;
};
#endif
