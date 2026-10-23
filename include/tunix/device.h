#ifndef TUNIX_DEVICE_H
#define TUNIX_DEVICE_H
#include <stdint.h>

#define TUNIX_DEVICE_IOCTL 0x54554401u
#define TUNIX_DEVICE_VERSION 1u

/* Initial Q35 EDU policy: one 8-KiB DMA arena, one MMIO page and one IRQ. */
enum {
    TUNIX_DEVICE_MANAGER = 1,
    TUNIX_DEVICE_LEASE,
    TUNIX_DEVICE_CLAIM,
    TUNIX_DEVICE_PREPARE,
    TUNIX_DEVICE_ACTIVATE,
    TUNIX_DEVICE_STATUS,
    TUNIX_DEVICE_REVOKE,
    TUNIX_DEVICE_ARM,
};

enum {
    TUNIX_DEVICE_PREPARING,
    TUNIX_DEVICE_ACTIVATING,
    TUNIX_DEVICE_ACTIVE,
    TUNIX_DEVICE_REVOKING,
    TUNIX_DEVICE_QUARANTINED,
    TUNIX_DEVICE_RETIRED,
    TUNIX_DEVICE_FAILED,
};

/* STATUS.argument on grant handles; the first revoke cause is retained unless
 * a failed reuse procedure establishes the more specific BUSY quarantine. */
enum {
    TUNIX_DEVICE_REASON_NONE,
    TUNIX_DEVICE_REASON_REVOKED,
    TUNIX_DEVICE_REASON_OWNER_LOST,
    TUNIX_DEVICE_REASON_FAULT,
    TUNIX_DEVICE_REASON_BUSY,
    TUNIX_DEVICE_REASON_LAST_SLOT,
};

/* Zero all output/reserved fields on input. A failed copy may leave tentative
 * FD numbers or VAs; they confer no authority unless the operation succeeds. */
struct tunix_device_request {
    uint32_t version, size, operation, flags;
    uint64_t id, argument;
    uint64_t mapping[2]; /* MMIO then DMA; inaccessible until activation. */
    int32_t descriptors[3];
    uint32_t state;
    uint64_t generation, sequence, bytes;
    uint64_t reserved[2];
};
#endif
