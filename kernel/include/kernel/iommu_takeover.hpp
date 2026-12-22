// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu_scope.hpp>
#include <kernel/pci_catalog.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::iommu {
// Trusted procedures must account for firmware/SMM/non-PCI traffic as well as
// every enumerated function covered by a unit. BME clear is a checked final gate,
// never a substitute for device-specific DMA drain and interrupt quiescence.
struct TakeoverProvider {
    void* context;
    bool (*platform)(void*, const Scope&);
    bool (*function)(void*, size_t index, const pci::Function&, const Scope&);
};

// Trusted physical provider contract, separate from the strict virtual default.
// Review must prove platform identity, complete ownership, disabled requester
// extensions and every supplied reservation. It is read-only and is repeated
// before activation; returning true is authority, not a diagnostic observation.
struct PhysicalTakeoverPolicy {
    void* context;
    bool (*review)(void*, const pci::Function&, const Scope&, const ReservedMemory*, size_t count);
    // Reviewed configuration-only host functions and bridge forwarding. No DMA context is
    // granted; live review still runs. Never use this for an active DMA engine.
    bool (*fixed_bus_master)(void*, const pci::Function&) = nullptr;
    // A root-complex function outside IVHD device ranges can belong to the
    // handoff without becoming an attachable DMA requester.
    bool (*platform_function)(const pci::Function&, Scope&) = nullptr;
    bool (*special_source)(const Scope&, uint8_t id, uint16_t requester, uint8_t flags) = nullptr;
    bool (*block_requester)(const pci::Function&) = nullptr;
};

struct PreservedDma {
    uint16_t requester = 0;
    size_t count = 0;
    OwnedArray<ReservedMemory> ranges;
};
enum class TakeoverState { planned, quiescing, ready, consumed, retained, refused };

struct TakeoverUnit {
    Scope scope{};
    size_t members = 0, requesters = 0;
    TakeoverState state = TakeoverState::planned;
    ScopeError refusal = ScopeError::none;
};

// Boot/control-plane owner serializes calls, pins discovery/catalog for this
// object's lifetime and keeps transport alive until every unit is terminal. No userspace facts, implicit identity maps, hardware
// writes or chipset identities in the planner. Activation consumes
// a successful whole-unit handoff exactly once; failure retains that transition.
class TakeoverPlan {
public:
    constexpr TakeoverPlan() = default;
    TakeoverPlan(const TakeoverPlan&) = delete;
    TakeoverPlan& operator=(const TakeoverPlan&) = delete;
    // Successful planning may contain refused units. Unsupported capabilities
    // close their entire segment and group-connected units, never just a member.
    // Unknown routing/firmware closure still fails the complete plan.
    bool prepare(const acpi::IoFirmware&, const pci::Discovery&, const pci::Catalog&, pci::Config);
    bool prepare_physical(const acpi::IoFirmware&, const pci::Discovery&, const pci::Catalog&,
                          pci::Config, PhysicalTakeoverPolicy);
    /** Each retained requester has an independent kernel-owned identity domain. */
    const PreservedDma* preserved(size_t unit, size_t ordinal = 0) const;
    bool quiesce(size_t unit, TakeoverProvider);
    bool consume(size_t unit, Scope&);
    bool covers(size_t unit, uint16_t requester) const;
    const TakeoverUnit* unit(size_t index) const;

    bool has_special_sources() const {
        return physical_.special_source != nullptr;
    }

    bool accepts_ioapic(const Scope& unit, uint8_t id, uint16_t rid, uint8_t flags) const {
        return !flags ||
               (physical_.special_source && physical_.special_source(unit, id, rid, flags));
    }

    size_t count() const {
        return ready_ ? count_ : 0;
    }

    uint64_t epoch() const {
        return epoch_;
    }

    ScopeError scope_error() const {
        return error_;
    }

    size_t failed_at() const {
        return failed_at_;
    }

private:
    bool prepare_impl(const acpi::IoFirmware&, const pci::Discovery&, const pci::Catalog&,
                      pci::Config);
    PhysicalTakeoverPolicy physical_{};

    struct UnitReservations {
        OwnedArray<PreservedDma> requesters;
        size_t count = 0;
    };

    OwnedArray<UnitReservations> preserved_;
    OwnedArray<bool> platform_only_;
    OwnedArray<size_t> retained_dma_;
    OwnedArray<TakeoverUnit> units_;
    OwnedArray<Scope> sources_;
    OwnedArray<size_t> membership_;
    size_t count_ = 0, functions_ = 0, failed_at_ = 0;
    uint64_t epoch_ = 0;
    const pci::Discovery* discovery_ = nullptr;
    const pci::Catalog* catalog_ = nullptr;
    pci::Config config_{};
    ScopeError error_ = ScopeError::none;
    bool attempted_ = false, ready_ = false;
    bool current() const;
    bool inspect(size_t function, bool require_stopped) const;
    bool verify(size_t unit);
};
}
