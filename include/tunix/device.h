#ifndef TUNIX_DEVICE_H
#define TUNIX_DEVICE_H
#include <stdint.h>

#define TUNIX_DEVICE_IOCTL 0x54554401u
#define TUNIX_DEVICE_CATALOG_IOCTL 0x54554402u
#define TUNIX_DEVICE_VERSION 3u

/* Reviewed policies own one bounded DMA arena, one MMIO region and one IRQ.
 * EDU: 8 KiB arena/one MMIO page; 82574L: 32 KiB arena/two queue MMIO pages.
 * PREPARE returns only an IRQ FD; the arena has no independent handle/lifetime.
 * Version 1's DMA/IRQ descriptor pair is no longer accepted. */
enum {
    TUNIX_DEVICE_MANAGER = 1,
    TUNIX_DEVICE_LEASE,
    TUNIX_DEVICE_CLAIM,
    TUNIX_DEVICE_PREPARE,
    TUNIX_DEVICE_ACTIVATE,
    TUNIX_DEVICE_STATUS,
    TUNIX_DEVICE_REVOKE,
    TUNIX_DEVICE_ARM,
    TUNIX_DEVICE_SCOPE,
    TUNIX_DEVICE_NIC_INFO, /* argument: MAC, low byte first; bytes: maximum raw frame (no FCS). */
    TUNIX_DEVICE_START_IO, /* After queue setup in ACTIVE; reviewed provider enables RX/TX. */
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
 * a failed reuse procedure establishes the more specific BUSY/READBACK quarantine. */
enum {
    TUNIX_DEVICE_REASON_NONE,
    TUNIX_DEVICE_REASON_REVOKED,
    TUNIX_DEVICE_REASON_OWNER_LOST,
    TUNIX_DEVICE_REASON_FAULT,
    TUNIX_DEVICE_REASON_BUSY,
    TUNIX_DEVICE_REASON_LAST_SLOT,
    TUNIX_DEVICE_REASON_READBACK,
    TUNIX_DEVICE_REASON_UNIT_FAULT,
};

/* Zero all output/reserved fields on input. A failed copy may leave tentative
 * FD numbers or VAs; they confer no authority unless the operation succeeds. */
struct tunix_device_request {
    uint32_t version, size, operation, flags;
    uint64_t id, argument;
    uint64_t mapping[2]; /* MMIO then DMA; inaccessible until activation. */
    /* MANAGER/CLAIM/SCOPE: [0]; LEASE: supervisor [0], ticket [1]; PREPARE: IRQ [0].
     * Unused output slots remain zero. */
    int32_t descriptors[3];
    uint32_t state;
    uint64_t generation, sequence, bytes;
    uint64_t epoch, policy; /* LEASE/SCOPE: exact catalog epoch and reviewed policy. */
    uint64_t reserved[2];
};

/* Manager-only, read-only bounded enumeration. Start with epoch=after=0;
 * continue with the returned epoch and previous record as `after`. A successful
 * end result has record=0. All other fields must be zero on input. A catalog
 * observation does not prove current grant eligibility. No physical addresses. */
struct tunix_device_catalog {
    uint32_t version, size;
    uint64_t epoch, after;
    uint64_t record, policy;
    uint32_t group, obligations;
    uint16_t vendor, device;
    uint32_t class_revision;
    uint64_t dma_bytes, iova_begin, iova_end;
    uint32_t dma_objects, irq_routes, dma_access, reserved;
};
#endif
