// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/service_policy.hpp>
#include "pci_msix.hpp"
#include "render_resources.hpp"
#include <kernel/pci_acquisition.hpp>

namespace kernel::iommu {
class Engine;
struct Domain;
}

struct tunix_device_request;

namespace kernel::device {

// Reviewed device operations beneath the shared grant/IOMMU/retirement owner.
// mask/arm/ack/pending run with IRQ exclusion and must remain nonblocking/GPR-only.
// quiescent is a nonblocking snapshot under group/unit admission locks.
// Drain/reset/readback run in thread context without group/unit submission locks.
/** Queue geometry discovered with bus mastering disabled and retained for the grant. */
struct QueueGeometry {
    // Boot-owned capability snapshot. Valid throughout reset and restart.
    void* transport = nullptr; ///< Boot-owned, aligned private storage sized by the provider.

    // Zero disables surface loans. The provider fills this only after
    // verifying the device layout while bus mastering is disabled.
    struct {
        size_t bootstrap_bytes{}, protected_prefix{};
    } surfaces;
    RenderResources render;

    size_t queue_bytes = 0; ///< Shared queue DMA bytes, excluding kernel-only tail pages.
};

enum class DriverClass { diagnostic, ethernet, graphics, audio };

struct Provider {
    DriverClass driver_class;
    char driver_path[sizeof(
        service_policy::Launch::executable)]; ///< Default executable for this reviewed device.
    const DevicePolicy* policy;
    uint64_t
        register_bytes; ///< Register aperture required by this backend. Acquisition proves the actual BAR extent.
    unsigned kernel_pages;
    bool (*quiescent)(volatile uint32_t*);
    bool (*readback)(volatile uint32_t*);
    bool (*drain)(volatile uint32_t*);
    bool (*sanitize)(volatile uint32_t*, uint64_t provider_frame, const QueueGeometry&);
    void (*mask)(volatile uint32_t*);
    void (*arm)(volatile uint32_t*);
    void (*ack)(volatile uint32_t*);
    bool (*pending)(volatile uint32_t*);
    void (*clear)(
        volatile uint32_t*); // After CPU/IRQ retirement; may differ from IRQ acknowledgment.
    bool (*start_io)(volatile uint32_t*, uint64_t provider_frame, const QueueGeometry&);
    bool (*nic_info)(volatile uint32_t*, const QueueGeometry&, tunix_device_request&);
    uint8_t register_bar = 0; ///< Explicit reviewed BAR; never inferred from device class.
    bool register_wide = false, register_prefetch = false;
    bool message_msix = false; ///< One kernel-owned MSI-X route for the whole grant.

    unsigned private_dma_pages = 0; ///< Tail pages withheld from userspace CPU mappings.
    bool (*discover_queues)(volatile uint32_t*, QueueGeometry&) = nullptr; ///< Boot, default-deny.

    // A full device reset may already have removed every queue binding.
    // Such providers must stay reset until the next grant is activated.
    bool drain_clears_configuration = false;
    // A retained firmware controller may carry its own whole-group proof.
    bool (*retained_firmware)(size_t index, uint64_t base, size_t bytes) = nullptr;

    /// With null storage, perform the same checks without retaining the decoded layout.
    bool (*validate_transport)(const uint8_t (&)[256], const pci::message_table::Bar (&)[6],
                               unsigned msix_cap, const DevicePolicy&, void* storage) = nullptr;

    void (*gpu_info)(const QueueGeometry&, tunix_device_request&) = nullptr;

    size_t transport_bytes = 0; ///< Trivially destructible private state retained across restarts.
    size_t transport_align = alignof(uint64_t);

    /** Firmware-owned resources needing a protocol-specific handoff before BAR
     * probing. The provider must prove ownership and return the retained record. */
    bool (*boot_requested)(const pci::Function&) = nullptr;
    bool (*boot_acquire)(pci::ConfigWriter, const pci::Inventory&, size_t, pci::AcquisitionClaims,
                         pci::DeviceAcquisition&) = nullptr;
    /// IRQ cause remains latched while masked, and pending() consumes it.
    bool latched_irq = false;
    /// The delegated register window can change MSI-X enable independently.
    bool driver_controls_msix = false;
    /// Establish upstream bus mastering only after the exact DMA domain is live.
    bool (*enable_upstream)(size_t, iommu::Engine&, const iommu::Domain&) = nullptr;

    /// Complete extents for the reviewed emulator boot path. Physical firmware
    /// acquisition uses its own proof and never invokes this callback.
    bool (*emulator_bars)(void*, const pci::Function&, pci::Bar*, size_t&) = nullptr;

    /// Harvest and acknowledge a topology event under the IRQ rearm lock.
    /// Must be bounded, allocation-free and leave queue completions intact.
    bool (*take_display_change)(volatile uint32_t*, const QueueGeometry&) = nullptr;

    /// Grant-owner setup operation under the control mutex. The provider
    /// validates the command and owns any MMIO writes. A failed hardware
    /// transition requires revocation before the backing can be reused.
    long (*audio_control)(volatile uint32_t*, const QueueGeometry&, uint64_t provider_frame,
                          tunix_device_request&) = nullptr;
    /// Read-only discovery data from the negotiated audio transport.
    void (*audio_info)(const QueueGeometry&, tunix_device_request&) = nullptr;

    /** Kernel-exclusive MSI-X route with persistent queue/configuration state.
     * A message needs no source acknowledgment. The queue owner can rescan
     * after coalescing, and the MSI-X PBA retains edges while throttled. */
    bool queue_edges = false;

    /** Decode only the policy-selected BAR shape. Acquisition still has to prove
     * the complete resource claim and config ownership before mapping it. */
    bool register_address(const pci::Function& function, uint64_t& output) const {
        if (register_bar >= 6 || (register_wide && register_bar == 5) || !register_bytes ||
            (register_bytes & 4095) || !kernel_pages ||
            uint64_t(kernel_pages) * 4096 > register_bytes)
            return false;
        const auto low = function.bars[register_bar];
        if ((low & 15) != unsigned((register_wide ? 4 : 0) | (register_prefetch ? 8 : 0)))
            return false;
        // A 64-bit BAR's upper word is never an independent register resource.
        for (unsigned i = 0; i < register_bar; ++i) {
            if (!(function.bars[i] & 1) && (function.bars[i] & 6) == 4) {
                if (i + 1 == register_bar)
                    return false;
                ++i;
            }
        }
        const uint64_t address =
            (low & ~15ull) | (register_wide ? uint64_t(function.bars[register_bar + 1]) << 32 : 0);
        if (!address || (address & 4095) || address > UINT64_MAX - register_bytes)
            return false;
        output = address;
        return true;
    }

    /** Check the acquired primary BAR before any register access. A larger
     * assigned BAR is valid. Only policy-listed windows may be delegated. */
    bool accepts_register_extent(const pci::DeviceAcquisition& acquired, uint64_t base) const {
        if (acquired.count > sizeof(acquired.extents) / sizeof(acquired.extents[0]))
            return false;
        bool found = false;
        for (size_t i = 0; i < acquired.count; ++i) {
            const auto& bar = acquired.extents[i];
            if (bar.index != register_bar)
                continue;
            if (found || bar.io || bar.wide != register_wide || bar.prefetch != register_prefetch ||
                bar.range.begin != base || bar.range.end <= base ||
                bar.range.end - base < register_bytes)
                return false;
            found = true;
        }
        return found;
    }
};

bool virtio_emulator_bars(void*, const pci::Function&, pci::Bar*, size_t&);
const Provider* reviewed_provider(const pci::Function&);

inline const Provider* emulated_endpoint(const pci::Function& f) {
    const auto* p = reviewed_provider(f);
    return p && p->emulator_bars ? p : nullptr;
}

inline const Provider* requested_boot_provider(const pci::Function& f) {
    const auto* p = reviewed_provider(f);
    return p && p->boot_requested && p->boot_requested(f) ? p : nullptr;
}
}
