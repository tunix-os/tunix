// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/dmar_handoff.hpp>
#include <kernel/pci_controller_survey.hpp>
#include <kernel/iommu_survey.hpp>
#include <kernel/iommu_scope.hpp>
#include <kernel/acpi.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/debug.hpp>

#if TUNIX_DIAGNOSTIC_BOOT
namespace kernel::iommu::dmar {

// Firmware identifies this page as a DRHD register aperture. Reject aliases of
// known interrupt/timer/ECAM/display apertures before even a read-only mapping.
void report_intel_registers(uint64_t base) {
    const auto& platform = acpi::platform();
    const auto& boot = memory::boot_information();
    if (!base || (base & 4095) || base > UINT64_MAX - 4096)
        return;
    auto overlaps = [&](uint64_t first, uint64_t bytes) {
        return bytes && first <= UINT64_MAX - bytes && base < first + bytes && first < base + 4096;
    };
    bool conflict = overlaps(platform.local_apic_address, 4096) ||
                    overlaps(boot.framebuffer().address, boot.framebuffer().bytes);
    for (size_t i = 0; i < platform.io_apic_count; ++i)
        conflict |= overlaps(platform.io_apics[i].address, 4096);
    for (size_t i = 0; i < platform.hpet_count; ++i)
        conflict |= platform.hpets[i].registers.space == 0 &&
                    overlaps(platform.hpets[i].registers.address, 4096);
    for (size_t i = 0; i < platform.io.ecam_count; ++i) {
        const auto& e = platform.io.ecam[i];
        conflict |= overlaps(e.base + (uint64_t(e.first_bus) << 20),
                             (uint64_t(e.last_bus) - e.first_bus + 1) << 20);
    }
    if (conflict ||
        !device::reserve_ownership({device::SpaceKind::memory, 0}, {base, base + 4096}, 0)) {
        KLOG(warning, "iommu-survey", "VT-d aperture refused at %x", base);
        return;
    }
    const auto mapping = memory::map_device({base}, 1, memory::Access::read_only);
    if (!mapping.base) {
        KLOG(warning, "iommu-survey", "VT-d read-only map refused at %x", base);
        return;
    }
    memory::Mapping check;
    if (!memory::query({reinterpret_cast<uintptr_t>(mapping.base)}, check) ||
        check.access != memory::Access::read_only || check.cache != memory::Cache::uncached)
        debug::panic("iommu-survey", "register mapping protection mismatch");
    const RegisterReader reader{
        mapping.base, [](void* context, unsigned offset, unsigned width, uint64_t& value) {
            if ((width != 4 && width != 8) || offset > 4096 - width || (offset & (width - 1)))
                return false;
            const auto address = reinterpret_cast<uintptr_t>(context) + offset;
            value = width == 4 ? *reinterpret_cast<volatile uint32_t*>(address)
                               : *reinterpret_cast<volatile uint64_t*>(address);
            return true;
        }};
    IntelSnapshot snapshot;
    const bool valid = survey_intel(reader, snapshot);
    if (!memory::unmap_device(mapping))
        debug::panic("iommu-survey", "register alias retirement failed");
    if (!valid) {
        KLOG(warning, "iommu-survey", "VT-d snapshot inaccessible or unstable at %x", base);
        return;
    }
    KLOG(info, "iommu-survey", "VT-d base=%x VER=%x CAP=%x ECAP=%x", base,
         uint64_t(snapshot.version), snapshot.capability, snapshot.extended);
    KLOG(info, "iommu-survey", "VT-d GSTS=%x RTADDR=%x FSTS=%x", uint64_t(snapshot.status),
         snapshot.root, uint64_t(snapshot.fault_status));
    KLOG(info, "iommu-survey", "VT-d IQA=%x IRTA=%x firmware-active=%u", snapshot.queue,
         snapshot.interrupts, uint64_t(snapshot.firmware_active()));
}

// Survey validated firmware, PCI state and read-only DRHD/qualified GGTT views.
// No BAR sizing, BME changes, graphics writes or hardware takeover.
void report_handoff_obligations(const acpi::IoFirmware& io) {
    const auto value = [](const uint8_t* p, unsigned bytes) {
        uint64_t result = 0;
        for (unsigned i = 0; i < bytes; ++i)
            result |= uint64_t(p[i]) << (8 * i);
        return result;
    };
    KLOG(info, "iommu-survey", "read-only firmware/PCI evidence; no hardware handoff");
    for (size_t i = 0; i < io.dmar.count; ++i) {
        const auto& record = io.dmar.records[i];
        const auto* p = io.dmar.bytes + record.offset;
        if (record.type == 0) {
            KLOG(info, "iommu-survey", "DRHD segment=%u registers=%x flags=%x size-code=%u",
                 value(p + 6, 2), value(p + 8, 8), uint64_t(p[4]), uint64_t(p[5]));
            report_intel_registers(value(p + 8, 8));
        } else if (record.type == 1) {
            KLOG(info, "iommu-survey", "RMRR segment=%u base=%x inclusive-end=%x", value(p + 6, 2),
                 value(p + 8, 8), value(p + 16, 8));
        } else {
            KLOG(info, "iommu-survey", "DMAR record type=%u bytes=%u", uint64_t(record.type),
                 uint64_t(record.length));
        }
    }
    const auto& discovery = pci::platform_discovery();
    if (discovery.state != pci::DiscoveryState::complete) {
        KLOG(warning, "iommu-survey", "routing skipped: incomplete PCI discovery");
        return;
    }
    pci::EcamTransport ecam{io.ecam, io.ecam_count};
    const pci::Config config{&ecam, pci::EcamTransport::read, 4096};
    const auto& inventory = discovery.inventory;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& function = inventory.functions[i];
        Scope scope{};
        const auto result = resolve(io, inventory, config, i, scope);
        const char* reason = "unknown";
        switch (result) {
        case ScopeError::none:
            reason = "resolved";
            break;
        case ScopeError::absent:
            reason = "absent";
            break;
        case ScopeError::unsupported:
            reason = "unsupported";
            break;
        case ScopeError::ambiguous:
            reason = "ambiguous";
            break;
        case ScopeError::topology:
            reason = "topology";
            break;
        case ScopeError::reserved:
            reason = "reserved-memory";
            break;
        }
        if (io.dmar.length) {
            auto* reservations = static_cast<ReservedMemory*>(
                memory::allocate_zeroed(io.dmar.count, sizeof(ReservedMemory)));
            if (io.dmar.count && !reservations) {
                KLOG(warning, "iommu-survey", "cannot allocate reservation report");
                return;
            }
            size_t obligations = 0;
            Scope observed;
            const auto inspected = inspect_intel_route(io, inventory, config, i, observed,
                                                       reservations, io.dmar.count, obligations);
            if (inspected == ScopeError::none) {
                KLOG(info, "iommu-survey",
                     "observed unit=%x requester=%x reserved-ranges=%u (no authority)",
                     observed.registers, uint64_t(observed.requester), uint64_t(obligations));
                for (size_t n = 0; n < obligations; ++n) {
                    const auto& extent = reservations[n];
                    KLOG(info, "iommu-survey", "required reserved extent [%x,%x)", extent.begin,
                         extent.end);
                    KLOG(info, "iommu-survey",
                         "reserved boot-map coverage=%u (not graphics ownership)",
                         uint64_t(memory::boot_information().reserved_dma_memory(
                             {extent.begin, extent.end})));
                }
            } else {
                KLOG(warning, "iommu-survey", "observational routing refused error=%u",
                     uint64_t(inspected));
            }
            device::survey_controller_configuration(inventory, i, config, reservations,
                                                    inspected == ScopeError::none ? obligations
                                                                                  : 0);
            memory::deallocate(reservations);
        } else {
            device::survey_controller_configuration(inventory, i, config, nullptr, 0);
        }
        const auto a = function.address;
        KLOG(info, "iommu-survey", "%u:%u:%u.%u BME=%u route=%s unit=%x", uint64_t(a.segment),
             uint64_t(a.bus), uint64_t(a.device), uint64_t(a.function),
             uint64_t((function.command >> 2) & 1), reason,
             result == ScopeError::none ? scope.registers : 0ull);
    }
    KLOG(info, "iommu-survey", "BME snapshot is not DMA drain, IRQ quiescence or firmware release");
}
}
#endif
