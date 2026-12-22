// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <tunix/hardware_info.h>
#include <kernel/smp.hpp>
#include <kernel/pci.hpp>
#include <kernel/xstate.hpp>
#include <kernel/clock.hpp>
#include <kernel/block_device.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/usb/inventory.hpp>

namespace kernel::user {
long hardware_query(uintptr_t address) {
    auto& caller = *current_task()->process;
    if (capability_mode(caller))
        return -TU_EPERM;
    struct tunix_hardware_query request{};
    if (!copy_from(*caller.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TU_HARDWARE_VERSION || request.bytes != sizeof(request) ||
        request.reserved[0] || request.reserved[1] ||
        (request.kind < TU_HARDWARE_CPU || request.kind > TU_HARDWARE_BLOCK_DETAIL) ||
        (!request.generation && request.cursor))
        return -TU_EINVAL;
    if (request.kind == TU_HARDWARE_USB) {
        const auto error = usb::inventory::query(request);
        if (error)
            return error;
        return copy_to(*caller.space, address, &request, sizeof(request)) ? 0 : -TU_EFAULT;
    }
    if (request.kind == TU_HARDWARE_BLOCK_MEDIA || request.kind == TU_HARDWARE_PARTITION) {
        const auto error = block::observation::query(request);
        if (error)
            return error;
        return copy_to(*caller.space, address, &request, sizeof(request)) ? 0 : -TU_EFAULT;
    }
    // CPU and PCI inventory is static. The permanent block registry can grow
    // while paginating, so use the sampled count as its boot-local generation.
    const auto kind = request.kind;
    const auto cursor = request.cursor;
    const bool blocks = kind == TU_HARDWARE_BLOCK || kind == TU_HARDWARE_BLOCK_DETAIL;
    const auto disk_count = blocks ? block::device_count() : 0;
    const uint64_t generation = uint64_t(disk_count) + 1;
    if (request.generation && request.generation != generation)
        return blocks ? -TU_EAGAIN : -TU_EINVAL;
    request = {};
    request.version = TU_HARDWARE_VERSION;
    request.bytes = sizeof(request);
    request.kind = kind;
    request.generation = generation;
    request.cursor = cursor;
    const auto& discovery = pci::platform_discovery();
    const bool cpu_kind = kind == TU_HARDWARE_CPU || kind == TU_HARDWARE_CPU_DETAIL;
    const bool pci_kind = kind == TU_HARDWARE_PCI || kind == TU_HARDWARE_PCI_DETAIL;
    request.total = cpu_kind   ? smp::online_count()
                    : pci_kind ? discovery.inventory.count
                               : disk_count;
    if (cursor > request.total)
        return -TU_EINVAL;
    request.status = !pci_kind || discovery.state == pci::DiscoveryState::complete
                         ? TU_HARDWARE_COMPLETE
                     : discovery.state == pci::DiscoveryState::partial ? TU_HARDWARE_PARTIAL
                                                                       : TU_HARDWARE_UNAVAILABLE;
    while (request.cursor < request.total && request.count < TU_HARDWARE_BATCH) {
        const auto index = request.cursor++;
        if (kind == TU_HARDWARE_CPU) {
            const auto& cpu = x86::cpu_at({uint32_t(index)});
            const auto& cap = cpu.capabilities;
            const auto& topo = cpu.topology;
            const auto group = x86::topology::get(index);
            auto& out = request.records.cpus[request.count];
            out.cpu = index;
            out.apic = topo.apic;
            out.signature = cap.signature;
            if (topo.core_known && group.core_known) {
                out.valid |= TU_CPU_CORE_KNOWN;
                out.core = topo.apic >> topo.smt_shift;
            }
            if (topo.package_known) {
                out.valid |= TU_CPU_PACKAGE_KNOWN;
                out.package = topo.apic >> topo.package_shift;
            }
            if (topo.cache_known && group.cache_known) {
                out.valid |= TU_CPU_CACHE_KNOWN;
                out.llc_level = topo.llc_level;
                out.llc_bytes = topo.llc_bytes;
            }
            out.siblings = group.siblings;
            out.llc_cpus = group.llc;
            out.enabled =
                (cpu.pcid_mode ? TU_ENABLED_PCID : 0) | (cpu.cet_active ? TU_ENABLED_CET : 0);
            out.advertised = (cap.pcid ? TU_HW_PCID : 0) | (cap.invpcid ? TU_HW_INVPCID : 0) |
                             (cap.waitpkg ? TU_HW_WAITPKG : 0) | (cap.mwaitx ? TU_HW_MWAITX : 0) |
                             (cap.clflushopt ? TU_HW_CLFLUSHOPT : 0) |
                             (cap.prefetchw ? TU_HW_PREFETCHW : 0);
            __builtin_memcpy(out.vendor, cap.vendor, sizeof(cap.vendor));
        } else if (kind == TU_HARDWARE_CPU_DETAIL) {
            const auto& cap = x86::cpu_at({uint32_t(index)}).capabilities;
            auto& out = request.records.cpu_details[request.count];
            out.cpu = index;
            out.valid = (cap.brand_known ? TU_CPU_BRAND_KNOWN : 0) |
                        (clock::common_tsc() ? TU_CPU_COMMON_TSC : 0);
            __builtin_memcpy(out.brand, cap.brand, sizeof(out.brand));
            out.advertised = cap.observation_features;
            out.xstate_enabled = x86::xstate::mask();
            out.common_tsc_hz = clock::common_tsc_frequency();
        } else if (kind == TU_HARDWARE_PCI_DETAIL) {
            const auto& f = discovery.inventory.functions[index];
            auto& out = request.records.pci_details[request.count];
            out.identity = index + 1;

            // Explicit pairs keep public bit numbers independent of enum order.
            constexpr struct {
                pci::Capability capability;
                uint32_t bit;
            } mappings[] = {{pci::pm, TU_PCI_PM},     {pci::msi, TU_PCI_MSI},
                            {pci::msix, TU_PCI_MSIX}, {pci::pcie, TU_PCI_PCIE},
                            {pci::acs, TU_PCI_ACS},   {pci::ari, TU_PCI_ARI},
                            {pci::ats, TU_PCI_ATS},   {pci::pasid, TU_PCI_PASID},
                            {pci::pri, TU_PCI_PRI},   {pci::sriov, TU_PCI_SRIOV}};

            static_assert(sizeof(mappings) / sizeof(mappings[0]) == pci::Capability::count);
            for (const auto& mapping : mappings) {
                if (f.capabilities[mapping.capability])
                    out.capabilities |= mapping.bit;
                if (f.ambiguous_capabilities & (1u << mapping.capability))
                    out.ambiguous |= mapping.bit;
            }
        } else if (kind == TU_HARDWARE_BLOCK_DETAIL) {
            const auto& m = block::device(index)->metadata;
            auto& out = request.records.block_details[request.count];
            out.identity = index + 1;
            out.unit = m.unit;
            out.flags = m.pci_valid ? TU_BLOCK_PCI_VALID : 0;
            out.segment = m.segment;
            out.bus = m.bus;
            out.slot = m.slot;
            out.function = m.function;
            out.transport = m.transport == block::Transport::ahci   ? TU_DISK_AHCI
                            : m.transport == block::Transport::nvme ? TU_DISK_NVME
                            : m.transport == block::Transport::usb  ? TU_DISK_USB
                                                                    : TU_DISK_UNKNOWN;
            for (size_t n = 0; n < sizeof(out.model); ++n)
                out.model[n] = m.model[n];
            for (size_t n = 0; n < sizeof(out.serial); ++n)
                out.serial[n] = m.serial[n];
        } else if (kind == TU_HARDWARE_BLOCK) {
            const auto& g = block::device(index)->geometry;
            auto& out = request.records.blocks[request.count];
            out.identity = index + 1;
            out.sectors = g.sectors;
            out.sector_bytes = g.sector_bytes;
            out.max_sectors = g.max_sectors;
            out.flags = (g.writable ? TU_BLOCK_WRITABLE : 0) | (g.flush ? TU_BLOCK_FLUSH : 0);
        } else {
            const auto& f = discovery.inventory.functions[index];
            auto& out = request.records.pci[request.count];
            out.identity = index + 1;
            out.segment = f.address.segment;
            out.bus = f.address.bus;
            out.slot = f.address.device;
            out.function = f.address.function;
            out.vendor = f.vendor;
            out.device = f.device_id;
            out.class_revision = f.class_revision;
            out.flags = f.diagnostic_only ? TU_PCI_DIAGNOSTIC_ONLY : 0;
            if (f.parent < discovery.inventory.count) {
                const auto parent = discovery.inventory.functions[f.parent].address;
                out.flags |= TU_PCI_PARENT_VALID;
                out.parent_segment = parent.segment;
                out.parent_bus = parent.bus;
                out.parent_slot = parent.device;
                out.parent_function = parent.function;
            }
        }
        ++request.count;
    }
    // No kernel pointers, BAR addresses, service tickets or live config reads.
    return copy_to(*caller.space, address, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}
}
