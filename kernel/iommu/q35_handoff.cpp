// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/q35_handoff.hpp>
#include <kernel/ahci.hpp>
#include <kernel/ahci_protocol.hpp>
#include <kernel/nvme.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/pci_laboratory.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/console.hpp>
#include <kernel/usb/xhci.hpp>
#include <kernel/usb/xhci_retirement.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/clock.hpp>

namespace kernel::iommu {
namespace {
bool nvme_controller(const pci::Function& f) {
    return TUNIX_NVME_BOOT && (f.class_revision >> 8) == 0x010802 && (f.header & 0x7f) == 0 &&
           f.capabilities[pci::msix] && !f.ambiguous_capabilities;
}

bool usb_controller(const pci::Function& f) {
    return (TUNIX_USB_START_TEST || TUNIX_USB_BOOT) && (f.class_revision >> 8) == 0x0c0330 &&
           (f.header & 0x7f) == 0 && f.capabilities[pci::msi] && !f.ambiguous_capabilities;
}

bool claim_controller(const pci::Inventory& inventory, size_t i, uint64_t base, uint64_t bytes) {
    if (!bytes || bytes > UINT64_MAX - base) {
        return false;
    }
    device::ResourceToken token;
    return i < inventory.count &&
           pci::reserve_platform_resource(i, device::SpaceKind::memory, {base, base + bytes}, i + 2,
                                          token);
}

bool stop_bus_master(const acpi::IoFirmware& io, const pci::Function& f) {
    const auto* ecam = pci::ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
    uint64_t physical;
    if (!ecam || !pci::ecam_address(*ecam, f.address, 4, 2, physical)) {
        return false;
    }
    auto mapping = memory::map_device({physical & ~4095ull}, 1);
    if (!mapping.base) {
        return false;
    }
    auto* value =
        reinterpret_cast<volatile uint16_t*>(reinterpret_cast<uintptr_t>(mapping.base) + 4);
    const uint16_t desired = *value & ~4u;
    *value = desired;
    const bool okay = *value == desired;
    return memory::unmap_device(mapping) && okay;
}
}

bool q35_target(const pci::Function& f) {
    return (f.vendor == 0x1234 && f.device_id == 0x11e8) ||
           (TUNIX_NIC_LAB && (f.class_revision >> 8) == 0x020000 && device::reviewed_provider(f));
}

bool q35_supported(const pci::Inventory& inventory, bool laboratory) {
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        const bool chipset =
            f.vendor == 0x8086 && (f.device_id == 0x29c0 || f.device_id == 0x2918 ||
                                   f.device_id == 0x2930 || f.device_id == 0x2922);
        if (!chipset && (f.header & 0x7f) != 1 && !(f.vendor == 0x1234 && f.device_id == 0x1111) &&
            !(f.vendor == 0x1022 && f.device_id == 0x1419) && !device::requested_boot_provider(f) &&
            !nvme_controller(f) && !usb_controller(f) &&
            !((laboratory && q35_target(f)) || device::emulated_endpoint(f))) {
            return false;
        }
    }
    return true;
}

bool q35_handoff_platform(void* context, const Scope&) {
    const auto& work = *static_cast<Q35Handoff*>(context);
    // Explicit emulator proof only: this fixture has no SMM/autonomous platform
    // DMA. Keep the identity check here, never in the general takeover planner.
    for (size_t i = 0; i < work.inventory->count; ++i) {
        const auto& host = work.inventory->functions[i];
        if (host.parent != SIZE_MAX || (host.class_revision >> 8) != 0x060000 ||
            host.vendor != 0x8086 || host.device_id != 0x29c0)
            continue;
        uint32_t identity;
        if (work.config.read(work.config.context, host.address, 0, 4, identity) &&
            identity == (uint32_t(host.device_id) << 16 | host.vendor))
            return true;
    }
    return false;
}

bool q35_handoff_function(void* context, size_t i, const pci::Function& f, const Scope& scope) {
    auto& work = *static_cast<Q35Handoff*>(context);
    const auto& inventory = *work.inventory;
    const bool chipset = f.vendor == 0x8086 &&
                         (f.device_id == 0x29c0 || f.device_id == 0x2918 || f.device_id == 0x2930);
    const bool bridge = (f.header & 0x7f) == 1;
    const bool display = f.vendor == 0x1234 && f.device_id == 0x1111;
    const bool unit = f.vendor == 0x1022 && f.device_id == 0x1419;
    const bool sata = f.vendor == 0x8086 && f.device_id == 0x2922;
    if (unit) {
        // OVMF can leave the emulated IOMMU PCI command's BME bit set even
        // though its engine is stopped. Verify the stopped state before this
        // fixture retires BME; never overwrite an active firmware engine.
        if (scope.vendor != Vendor::amd || !scope.registers) {
            return false;
        }
        // The unit's PCI function can itself be a requester owned by another
        // engine. Resolve its control bank by firmware unit identity, not by
        // the requester scope passed to this whole-unit handoff callback.
        const uint16_t identity =
            (uint16_t(f.address.bus) << 8) | (uint16_t(f.address.device) << 3) | f.address.function;
        uint64_t registers_address = 0;
        if (!work.plan) {
            return false;
        }
        for (size_t n = 0; n < work.plan->count(); ++n) {
            const auto& unit_scope = work.plan->unit(n)->scope;
            if (unit_scope.vendor == Vendor::amd && unit_scope.segment == f.address.segment &&
                unit_scope.unit_id == identity) {
                if (registers_address) {
                    return false;
                }
                registers_address = unit_scope.registers;
            }
        }
        if (!registers_address) {
            return false;
        }
        auto mapping = memory::map_device({registers_address}, 1);
        if (!mapping.base) {
            return false;
        }
        const auto* registers = static_cast<volatile uint64_t*>(mapping.base);
        const bool stopped = registers[0x18 / 8] == 0;
        if (!memory::unmap_device(mapping) || !stopped) {
            return false;
        }
    } else if (device::requested_boot_provider(f)) {
        if (!pci::retained_acquisition(pci::platform_catalog().epoch, i + 1))
            return false;
    } else if (nvme_controller(f)) {
        uint64_t base, prefix;
        const auto rid =
            (uint64_t(f.address.bus) << 8) | (f.address.device << 3) | f.address.function;
        if (!pci::assigned_memory_bar(f, 0, base) ||
            !pci::bootstrap_bar_span(work.config, f, 0, 4096, prefix) || prefix > UINT32_MAX ||
            !pci::exclusive_bar_start(inventory, i, 0, base, prefix) ||
            !device::reserve_ownership({device::SpaceKind::configuration, f.address.segment},
                                       {rid, rid + 1}, i + 2) ||
            !claim_controller(inventory, i, base, prefix))
            return false;
        const auto* ecam =
            pci::ecam_for_bus(work.io->ecam, work.io->ecam_count, f.address.segment, f.address.bus);
        uint64_t physical;
        if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, physical))
            return false;
        auto cfg = memory::map_device({physical}, 1);
        if (!cfg.base)
            return false;
        auto* msix = reinterpret_cast<volatile uint16_t*>(uintptr_t(cfg.base) +
                                                          f.capabilities[pci::msix] + 2);
        *msix = (*msix | 0x4000) & ~0x8000;
        const bool masked = (*msix & 0xc000) == 0x4000;
        if (!memory::unmap_device(cfg) || !masked)
            return false;
        auto map = memory::map_device({base}, 1);
        if (!map.base)
            return false;
        device::ControllerStop stopped;
        const bool halted = device::stop_nvme(device::mapped_controller(map.base, 4096), stopped);
        size_t bytes;
        if (!memory::unmap_device(map) || !halted || !stop_bus_master(*work.io, f) ||
            !pci::measure_stopped_bar(i, work.config, 0, prefix, bytes) ||
            !nvme::claim(i, base, bytes))
            return false;
    } else if (usb_controller(f)) {
        // Claim the initial registers for firmware retirement. PCI supplies
        // the complete runtime aperture once the controller has stopped DMA.
        uint64_t base, bootstrap;
        const uint64_t rid =
            (uint64_t(f.address.bus) << 8) | (uint64_t(f.address.device) << 3) | f.address.function;
        device::ResourceToken prefix;
        if (!pci::assigned_memory_bar(f, 0, base) ||
            !pci::bootstrap_bar_span(work.config, f, 0, 4096, bootstrap) ||
            bootstrap > UINT32_MAX ||
            !device::reserve_ownership({device::SpaceKind::configuration, f.address.segment},
                                       {rid, rid + 1}, i + 2) ||
            !pci::reserve_platform_resource(i, device::SpaceKind::memory, {base, base + bootstrap},
                                            i + 2, prefix))
            return false;
        const auto* ecam =
            pci::ecam_for_bus(work.io->ecam, work.io->ecam_count, f.address.segment, f.address.bus);
        uint64_t physical;
        if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, physical))
            return false;
        size_t bytes;
        if (!usb::xhci::claim_firmware_registers(i, base, bootstrap) ||
            usb::xhci::retire_firmware_xhci(physical, base, bootstrap, rid,
                                            f.capabilities[pci::msi], f.capabilities[pci::msix],
                                            f.capabilities[pci::pcie]) ||
            !pci::measure_stopped_bar(i, work.config, 0, bootstrap, bytes) ||
            !usb::xhci::retain(i, base, bytes))
            return false;
    } else if (sata) {
        // QEMU ICH9 AHCI: boot firmware must have no queued commands. This
        // is a bounded handoff check, not a storage driver or reset claim.
        uint64_t base;
        constexpr size_t prefix = memory::page_size;
        if (!pci::assigned_memory_bar(f, 5, base) ||
            !pci::exclusive_bar_start(inventory, i, 5, base, prefix) ||
            !claim_controller(inventory, i, base, prefix))
            return false;
        auto mapping = memory::map_device({base}, 1);
        if (!mapping.base)
            return false;
        auto* reg = static_cast<volatile uint32_t*>(mapping.base);
        const auto ports = reg[0xc / 4];
        const size_t pages = (ahci::port_register_bytes(ports) + prefix - 1) / prefix;
        const size_t bytes = pages * prefix;
        if (pages > 1) {
            if (!memory::unmap_device(mapping) ||
                !pci::exclusive_bar_start(inventory, i, 5, base, bytes) ||
                !claim_controller(inventory, i, base + prefix, bytes - prefix))
                return false;
            mapping = memory::map_device({base}, pages);
            if (!mapping.base)
                return false;
            reg = static_cast<volatile uint32_t*>(mapping.base);
        }
        const auto span = ahci::port_span(ports, bytes);
        bool idle = span && !(reg[4 / 4] & 1); // HBA reset not in progress.
        for (unsigned p = 0; p < span; ++p) {
            if (ports & (1u << p)) {
                const unsigned offset = (0x100 + p * 0x80) / 4;
                idle &= reg[offset + 0x34 / 4] == 0 && reg[offset + 0x38 / 4] == 0;
            }
        }
        if (!memory::unmap_device(mapping) || !idle ||
            (TUNIX_AHCI_BOOT && f.parent != SIZE_MAX && !ahci::claim(i, base, bytes))) {
            return false;
        }
    } else if (!chipset && !bridge && !display && !unit &&
               !((work.laboratory && q35_target(f)) || device::emulated_endpoint(f))) {
        console::printf("iommu: unsupported handoff device=%x:%x\n", uint64_t(f.vendor),
                        uint64_t(f.device_id));
        return false;
    }
    if (device::emulated_endpoint(f) &&
        !pci::retained_acquisition(pci::platform_catalog().epoch, i + 1)) {
        return false;
    }
    // The reviewed Q35 chipset retains firmware configuration leases;
    // this procedure is a fixture-specific handoff, not general physical policy.
    // Reserve candidate/path configuration, including ACS/bridge routing, against
    // later AML access. Chipset functions keep their firmware claims and are not
    // grantable. Reusing the acquisition owner preserves prior EDU claims.
    const uint64_t requester =
        (uint64_t(f.address.bus) << 8) | (uint64_t(f.address.device) << 3) | f.address.function;
    if ((bridge || (TUNIX_AHCI_BOOT && sata && f.parent != SIZE_MAX) ||
         ((work.laboratory && q35_target(f)) || device::emulated_endpoint(f))) &&
        !device::reserve_ownership({device::SpaceKind::configuration, f.address.segment},
                                   {requester, requester + 1}, i + 2)) {
        return false;
    }
    if (!stop_bus_master(*work.io, f))
        return false;
    return true;
}

}
