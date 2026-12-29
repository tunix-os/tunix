// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/service_policy.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/service_device_identity.hpp>

namespace kernel::service_instance {
using service_image::Role;

/// Counts are derived from boot-admitted resources, never driver requests.
struct DeviceCounts {
    size_t network{}, display{}, audio{};
};
class Ledger;
class Charge;

// Embedded in a pinned process; never copied into fork children. The ledger
// owns the charge until explicit reclamation, including failed preparation,
// revoked images and retired-but-held processes. No destructor releases it.
class Lease {
public:
    Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    // The process adapter reserves before publication and reclaims only after
    // its final pin. Under that ownership rule this immutable membership test
    // needs no lock; active/closed state still belongs to the serialized ledger.
    bool held() const {
        return owner_ != nullptr;
    }

private:
    friend class Ledger;
    Ledger* owner_ = nullptr;
    const service_policy::Profile* profile_ = nullptr;
    uint64_t incarnation_ = 0, image_ = 0;
    bool active_ = false, closed_ = false;
    service_policy::Budget used_{};
    DeviceIdentity device_{};
};

// A reserved authority bundle. Its adapter pins the lease owner until release,
// including after CPU detachment and throughout hardware quarantine.
class Charge {
public:
    Charge() = default;
    Charge(const Charge&) = delete;
    Charge& operator=(const Charge&) = delete;

private:
    friend class Ledger;
    Ledger* owner_ = nullptr;
    Lease* lease_ = nullptr;
    service_policy::Budget amount_{};
};

// Live operations require caller serialization and allocate no memory.
class Ledger {
public:
    Ledger() = default;
    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;
    /// Size hardware accounting once, before publishing device services.
    bool prepare_devices(uint64_t epoch, size_t records, DeviceCounts counts);
    bool reserve(Lease&, Role, uint64_t incarnation, uint64_t image);
    bool activate(Lease&, uint64_t incarnation, uint64_t image);
    Role role(const Lease&, uint64_t incarnation, uint64_t image) const;
    void revoke(Lease&);
    // Only after ALL resources owned by this instance are reclaimed. The
    // grant adapter pins the owner through final reclamation, including quarantine.
    bool reclaim(Lease&);
    bool charge(Lease&, uint64_t incarnation, uint64_t image, const service_policy::Budget&,
                Charge&);
    /// Adjust an existing byte-only charge owned by this active lease.
    bool resize_dma(Lease&, uint64_t incarnation, uint64_t image, Charge&, uint64_t bytes);
    bool release(Charge&);
    /// Atomically charge a hardware bundle and its per-device retained-instance
    /// slot. The slot survives grant release/revoke until final Lease reclamation.
    bool charge_device(Lease&, uint64_t incarnation, uint64_t image, DeviceIdentity,
                       const service_policy::Budget&, Charge&);
    DeviceIdentity device(const Lease&) const;

private:
    static constexpr unsigned instances_per_device = 2;

    struct DeviceRetention {
        uint8_t retained[service_image::role_count]{};
    };

    OwnedArray<DeviceRetention> devices_;
    uint64_t catalog_epoch_ = 0;

    struct DeviceCeiling {
        uint32_t instances{};
        service_policy::Budget total{};
    };

    DeviceCeiling nic_{}, gpu_{}, audio_{};
    const DeviceCeiling* device_ceiling(Role) const;

    uint32_t retained_[service_image::role_count]{};
    service_policy::Budget used_[service_image::role_count]{};
};
}
