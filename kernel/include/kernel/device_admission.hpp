// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_contract.hpp>
#include <kernel/pci_catalog.hpp>

namespace kernel::device {
enum DmaAccess : uint8_t { device_read = 1, device_write = 2 };

struct DeviceLimits {
    uint64_t dma_bytes = 0; ///< Maximum charged DMA backing bytes.
    Range iova{};           ///< Allowed device-visible address interval, not a CPU mapping.
    uint32_t dma_objects = 0, irq_routes = 0;
    uint8_t dma_access = 0; ///< Allowed device-read/device-write directions.
};

struct RegisterRegion {
    uint64_t offset = 0, bytes = 0; ///< Reviewed byte extent within the selected BAR.
    uint8_t bar = 0;                ///< PCI BAR index; does not itself authorize mapping.
    bool writable = false;
};

/**
 * Kernel-owned, immutable policy, never a userspace manifest. All exposed pages
 * and their indirect/command effects are one reviewed authority profile. Requests
 * can narrow enforced DMA/IRQ limits, not invent byte-level register permissions.
 * Device-specific handoff/retirement procedures remain trusted adapter code.
 */
struct DevicePolicy {
    uint64_t id = 0;
    uint16_t vendor = 0, device = 0;
    uint32_t class_code = 0;
    uint8_t revision_first = 0, revision_last = 0;
    const RegisterRegion* regions = nullptr;
    size_t region_count = 0;
    const char* effects = nullptr; ///< Review description, not an executable filter.
    DeviceLimits limits{};
    const char* sdk = nullptr;        ///< Exact SDK descriptor for this reviewed device.
    const char* legacy_sdk = nullptr; ///< Optional compatible installed driver contract.
};

bool valid_policy(const DevicePolicy&);
bool matches(const DevicePolicy&, const pci::Function&);
bool within(const DeviceLimits& requested, const DeviceLimits& ceiling);

/**
 * One delegated group/profile. The runtime must pin and authenticate its manager
 * incarnation/image; these kernel-only values do not authenticate a syscall.
 */
struct GroupAuthority {
    uint64_t epoch = 0, manager = 0;
    uint32_t group = 0;
    const DevicePolicy* policy = nullptr; ///< Borrowed immutable reviewed profile.
    DeviceLimits limits{};
};

struct UnitIdentity {
    const void* unit = nullptr;
    uint64_t epoch = 0;
    bool operator==(const UnitIdentity&) const = default;
};

/**
 * Read-only trusted evidence check for EVERY member, including blocked siblings.
 * Verify current firmware/config/resource ownership, complete requester aliases,
 * consumed whole-unit handoff, healthy translation/IRQ protection, policy effects
 * and region extents. Diagnostic capability coverage needs explicit review.
 * Unexposed members must be exclusively handed over and remain blocked. Return
 * the pinned engine identity; cross-engine groups are rejected by the common code.
 * No hardware mutation, acquisition, reentry or userspace assertions here. The
 * caller serializes against changes in this evidence through final publication.
 */
struct AdmissionProvider {
    void* context = nullptr;
    bool (*member)(void*, uint64_t record, const pci::Function&, const pci::CatalogRecord&,
                   const GroupAuthority&, const DeviceLimits&, bool exposed,
                   UnitIdentity&) = nullptr;
};

enum class AdmissionError { none, invalid, stale, policy, scope, busy, unsupported, protection };
class GroupClaims;

/**
 * Caller-owned and nonmovable. Pins to policy/catalog/lifecycle/engine and cleanup
 * ownership must outlive this record. Destruction never releases an owned group.
 *
 * Non-RAII record of exclusive whole-group ownership.
 * Acquire through GroupClaims, close admission before teardown, and release only
 * after the associated lifecycle proves reclamation and device reuse.
 * @see [Subsystem contract](device-protection.md)
 */
class GroupLease {
public:
    constexpr GroupLease() = default;
    GroupLease(const GroupLease&) = delete;
    GroupLease& operator=(const GroupLease&) = delete;

    bool held() const {
        return registry_ != nullptr;
    }

    bool closed() const {
        return closed_;
    }

private:
    friend class GroupClaims;
    GroupClaims* registry_ = nullptr;
    GroupAuthority authority_{};
    DeviceLimits requested_{};
    UnitIdentity unit_{};
    Lifecycle* lifecycle_ = nullptr;
    uint64_t record_ = 0;
    bool closed_ = false;
};

/**
 * One externally serialized ownership index for a pinned immutable catalog.
 * Synchronous control plane only: no allocation, locks or hardware writes inside.
 * A lease reserves the entire group before setup. Revalidate before publishing
 * descriptors/starting hardware, under the same ownership serialization. This
 * gate alone grants no MMIO/DMA access and performs no reset.
 *
 * Common authority gate shared by reviewed kernel and userspace device owners.
 * Keep the discovery/catalog and provider evidence pinned, and serialize the
 * acquire/revalidate/publication sequence externally. Scope does not imply DMA.
 * @see [Subsystem contract](device-protection.md)
 */
class GroupClaims {
public:
    constexpr GroupClaims() = default;
    GroupClaims(const GroupClaims&) = delete;
    GroupClaims& operator=(const GroupClaims&) = delete;
    bool initialize(const pci::Discovery&, const pci::Catalog&);

    /// Even a failed first initialization pins the catalog contract.
    bool started() const {
        return attempted_;
    }

    AdmissionError acquire(const GroupAuthority&, uint64_t record, const DeviceLimits&,
                           AdmissionProvider, Lifecycle&, GroupLease&);
    /// Preparing only; repeat live evidence before committing descriptor or
    /// hardware publication. Failure revokes but retains the existing lease.
    AdmissionError revalidate(const GroupAuthority&, AdmissionProvider, GroupLease&);
    bool close(GroupLease&);
    bool release(GroupLease&); ///< Bound lifecycle must prove reclamation AND reuse.

private:
    const pci::Discovery* discovery_ = nullptr;
    const pci::Catalog* catalog_ = nullptr;
    uint64_t epoch_ = 0;
    size_t count_ = 0, groups_ = 0;
    bool attempted_ = false;
    OwnedArray<GroupLease*> owners_;
    bool current() const;
    bool owns(const GroupLease&) const;
    AdmissionError review(const GroupAuthority&, uint64_t, const DeviceLimits&, AdmissionProvider,
                          UnitIdentity&) const;
};
}

namespace kernel::device {
/**
 * Boot initialization precedes runtime admission. One shared registry for kernel
 * and userspace owners; kernel leases are boot-long, immutable after startup.
 */
GroupClaims& platform_group_claims();
bool initialize_platform_group_claims();
}
