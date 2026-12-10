#ifndef TUNIX_INTEL_DISPLAY_H
#define TUNIX_INTEL_DISPLAY_H
#include <stdint.h>

#define TUNIX_INTEL_DISPLAY_IOCTL 0x54554749u
#define TUNIX_INTEL_DISPLAY_VERSION 2u

enum {
    TU_INTEL_DISPLAY_INFO = 1,
    TU_INTEL_DISPLAY_BIND,
    TU_INTEL_DISPLAY_RELEASE,
    TU_INTEL_DISPLAY_ARM,
    TU_INTEL_DISPLAY_RESTORE,
    TU_INTEL_DISPLAY_STAGING,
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
 */
struct tunix_intel_display {
    uint32_t version, size, operation, reserved;
    uint64_t bytes, identity, address, offset;
    uint32_t width, height, pitch, flags; ///< INFO. Zero dimensions indicate firmware fallback.
};
#endif
