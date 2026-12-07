/** @file
 * Reviewed device grants for authorized managers and driver instances.
 * Catalog records identify candidates; only successful grant operations confer
 * access. Private IPC services cannot obtain hardware authority from record IDs.
 * DMA backing remains grant-owned until hardware retirement is proven, including
 * after driver exit; quarantine is not permission to reuse it.
 * @see [Native service author guide](native-services.md)
 * @see [Admission, ownership and retirement](device-protection.md)
 */
#ifndef TUNIX_DEVICE_H
#define TUNIX_DEVICE_H
#include <stdint.h>

#define TUNIX_DEVICE_IOCTL 0x54554401u
#define TUNIX_DEVICE_CATALOG_IOCTL 0x54554402u
#define TUNIX_DEVICE_VERSION 3u

/* Reviewed policies own one bounded DMA arena, one MMIO region and one IRQ.
 * EDU: 8 KiB arena/one MMIO page; 82574L: 32 KiB arena/two queue MMIO pages.
 * Modern virtio-net: 72 KiB per compiled queue pair and one notify page.
 * The kernel retains an additional control page outside the CPU mapping.
 * NIC_INFO.sequence reports negotiated pairs (1..16); PREPARE.policy identifies
 * the reviewed backend (2=82574L, 3=modern virtio-net).
 * RTL8168H: 648 KiB arena and the complete 4-KiB BAR2 register page. Unlike
 * virtual providers, this explicitly includes NIC-local reset/PHY/indirect
 * configuration; external IOMMU/interrupt remapping remains kernel-owned.
 * Policy 4 selects this opt-in, exact-board provider.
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
    /** argument: MAC, low byte first. bytes: maximum raw frame without FCS.
     * sequence: queue pairs. mapping[0/1]: virtio RX/TX descriptor counts,
     * zero for other providers.
     */
    TUNIX_DEVICE_NIC_INFO,
    TUNIX_DEVICE_START_IO, /* After queue setup in ACTIVE; reviewed provider enables RX/TX. */
    TUNIX_DEVICE_REARM_PENDING, /* Sole IRQ consumer scanned its queues after POLLIN. */
    /** Active virtio GPU grant. argument: controlq depth; sequence: doorbell
     * offset in the exposed page; bytes: advertised scanouts; flags bit 0: EDID. */
    TUNIX_DEVICE_GPU_INFO,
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

/** Versioned operation envelope; interpretation depends on operation and handle.
 * Zero all output/reserved fields on input. A failed copy may leave tentative
 * FD numbers or VAs; they confer no authority unless the operation succeeds.
 * Preserve the grant identity across STATUS/ARM and retirement; a state snapshot
 * is not a guarantee that a concurrent fault cannot revoke access.
 */
struct tunix_device_request {
    /// ABI version, structure size, operation selector and operation-specific flags.
    uint32_t version, size, operation, flags;
    uint64_t id, argument;
    uint64_t mapping[2]; ///< PREPARE: MMIO/DMA addresses, inactive until activation. GPU_INFO: aperture bytes in [0], negotiated render capset count in [1].
    /** MANAGER/CLAIM/SCOPE: [0]; LEASE: supervisor [0], ticket [1]; PREPARE: IRQ [0].
     * Unused output slots remain zero. */
    int32_t descriptors[3];
    uint32_t state; ///< Observed lifecycle state, not an independent access capability.
    uint64_t generation, sequence, bytes;
    uint64_t epoch, policy; ///< LEASE/SCOPE: exact catalog epoch and reviewed policy.
    uint64_t reserved[2]; ///< Must remain zero; reserved for versioned extensions.
};

/** Manager-only, read-only bounded enumeration. Start with epoch=after=0;
 * continue with the returned epoch and previous record as `after`. A successful
 * end result has record=0. All other fields must be zero on input. A catalog
 * observation does not prove current grant eligibility. No physical addresses. */
struct tunix_device_catalog {
    uint32_t version, size; ///< Required ABI version and structure size.
    uint64_t epoch, after; ///< Catalog incarnation and continuation cursor; not array indices.
    uint64_t record, policy; ///< Exact candidate and reviewed policy identities, not grants.
    uint32_t group, obligations; ///< Isolation group and provider handoff requirements.
    uint16_t vendor, device; ///< PCI identifiers for reporting and driver selection.
    uint32_t class_revision;
    /// Reviewed DMA budget and device-visible address window, not physical addresses.
    uint64_t dma_bytes, iova_begin, iova_end;
    uint32_t dma_objects, irq_routes, dma_access, reserved;
};
#endif
