// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_catalog.hpp>
#include <kernel/pci.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/iommu_laboratory.hpp>
#include <kernel/iommu_platform.hpp>
#include <kernel/clock.hpp>
#include <kernel/cpu.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
void hex(char* out, uint64_t value, unsigned digits) {
    for (unsigned i = 0; i < digits; ++i) {
        out[digits - i - 1] = "0123456789abcdef"[value & 15];
        value >>= 4;
    }
}

const char* class_name(uint32_t revision) {
    switch (revision >> 16) {
    case 0x0100:
        return "SCSI controller";
    case 0x0101:
        return "IDE controller";
    case 0x0106:
        return "SATA controller";
    case 0x0108:
        return "NVM controller";
    case 0x0200:
        return "Ethernet controller";
    case 0x0280:
        return "network controller";
    case 0x0300:
        return "VGA controller";
    case 0x0302:
        return "3D controller";
    case 0x0403:
        return "audio controller";
    case 0x0600:
        return "host bridge";
    case 0x0601:
        return "ISA bridge";
    case 0x0604:
        return "PCI bridge";
    case 0x0806:
        return "IOMMU";
    case 0x0c03:
        return "USB controller";
    case 0x0c05:
        return "SMBus controller";
    default:
        return "device";
    }
}

const char* access_name(unsigned access) {
    return access == 1 ? "CF8" : access == 2 ? "ECAM" : access == 3 ? "mixed" : "none";
}
}

void print_platform_summary() {
    const auto& acpi = acpi::platform();
    uint64_t enabled = 0;
    for (size_t i = 0; i < acpi.processor_count; ++i) {
        enabled += acpi.processors[i].enabled;
    }
    KLOG(info, "acpi", "RSDP revision=%u %s OEM=%s table=%s", uint64_t(acpi.rsdp_revision),
         acpi.used_xsdt ? "XSDT" : "RSDT", acpi.oem_id, acpi.oem_table_id);
    KLOG(info, "platform", "CPUs enabled=%u online=%u IOAPICs=%u mode=%s overrides=%u", enabled,
         uint64_t(smp::online_count()), uint64_t(acpi.io_apic_count),
         x86::current_cpu().x2apic_mode ? "x2APIC" : "xAPIC", uint64_t(acpi.override_count));
    KLOG(info, "clock", "selected=%s HPET=%s ACPI-PM=%s",
         clock::common_tsc()       ? "TSC"
         : clock::hpet_registers() ? "HPET"
                                   : "ACPI-PM",
         acpi.hpet_count ? "available" : "absent", acpi.pm_timer.address ? "available" : "absent");
    const auto& d = platform_discovery();
    const auto& roots = acpi::namespace_roots();
    const auto& io = acpi.io;
    KLOG(info, "pci", "firmware MCFG=%u DMAR=%u IVRS=%u", uint64_t(io.ecam_count),
         uint64_t(io.dmar.count), uint64_t(io.ivrs.count));
    if (io.dmar.length) {
        uint64_t units = 0, reservations = 0;
        for (size_t i = 0; i < io.dmar.count; ++i) {
            units += io.dmar.records[i].type == 0;
            reservations += io.dmar.records[i].type == 1;
        }
        KLOG(info, "iommu", "DMAR revision=%u decoded=%s units=%u reserved-DMA-regions=%u flags=%x",
             uint64_t(io.dmar.bytes[8]), io.dmar.understood ? "yes" : "no", units, reservations,
             uint64_t(io.dmar.bytes[37]));
    }
    const auto& catalog = platform_catalog();
    KLOG(info, "pci", "catalog epoch=%u functions=%u isolation-groups=%u grants=0", catalog.epoch,
         uint64_t(catalog.count), uint64_t(catalog.groups));
    unsigned access = 0;
    for (size_t i = 0; i < d.count; ++i) {
        const auto& r = d.roots[i];
        access |= r.access;
        KLOG(info, "pci", "root %s segment=%u buses=%u..%u access=%s discovery=%s",
             roots.roots[i].path.data, uint64_t(r.root.segment), uint64_t(r.root.bus),
             uint64_t(r.root.last_bus), access_name(r.access), discovery_state_string(r.state));
        if (r.state == DiscoveryState::failed) {
            KLOG(warning, "pci", "root failure: %s at %x:%x:%x.%x offset=%x", error_string(r.error),
                 uint64_t(r.stopped_at.segment), uint64_t(r.stopped_at.bus),
                 uint64_t(r.stopped_at.device), uint64_t(r.stopped_at.function),
                 uint64_t(r.last_offset));
        }
    }
    uint64_t diagnostic = 0;
    for (size_t i = 0; i < d.inventory.count; ++i) {
        const auto& f = d.inventory.functions[i];
        char bdf[] = "0000:00:00.0", id[] = "0000:0000";
        hex(bdf, f.address.segment, 4);
        hex(bdf + 5, f.address.bus, 2);
        hex(bdf + 8, f.address.device, 2);
        hex(bdf + 11, f.address.function, 1);
        hex(id, f.vendor, 4);
        hex(id + 5, f.device_id, 4);
        const char* express = f.capabilities[pcie] ? "PCIe " : "";
        const char* msi_cap = f.capabilities[msi] ? "MSI " : "";
        const char* msix_cap = f.capabilities[msix] ? "MSI-X" : "";
        diagnostic += f.diagnostic_only;
        if ((f.header & 0x7f) == 1) {
            KLOG(info, "pci", "%s %s [%s] buses=%u..%u caps={%s%s%s}", bdf,
                 class_name(f.class_revision), id, uint64_t(f.secondary), uint64_t(f.subordinate),
                 express, msi_cap, msix_cap);
        } else {
            KLOG(info, "pci", "%s %s [%s] class=%x caps={%s%s%s}", bdf,
                 class_name(f.class_revision), id, uint64_t(f.class_revision >> 8), express,
                 msi_cap, msix_cap);
        }
    }
    KLOG(info, "pci",
         "read-only inventory %s functions=%u transport=%s roots=%u diagnostic-only=%u",
         discovery_state_string(d.state), uint64_t(d.inventory.count), access_name(access),
         uint64_t(d.count), diagnostic);
    KLOG(info, "iommu", "DMAR=%s IVRS=%s DMA=%s interrupt-remapping=%s",
         io.dmar.length ? "present" : "absent", io.ivrs.length ? "present" : "absent",
         iommu::platform_dma_active()     ? "active (default-deny)"
         : iommu::laboratory_dma_active() ? "active (laboratory)"
                                          : "not enabled by tunix",
         iommu::platform_interrupts_active()     ? "active"
         : iommu::laboratory_interrupts_active() ? "active (laboratory)"
                                                 : "not enabled by tunix");
}
}
