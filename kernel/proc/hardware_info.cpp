#include "user_internal.hpp"
#include <tunix/hardware_info.h>
#include <kernel/smp.hpp>
#include <kernel/pci.hpp>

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
        (request.kind != TU_HARDWARE_CPU && request.kind != TU_HARDWARE_PCI) ||
        (request.generation && request.generation != 1) || (!request.generation && request.cursor))
        return -TU_EINVAL;
    // Both inventories are boot-published and immutable before userspace starts.
    // Generation 1 is scoped to this boot, not persistent machine identity.
    const auto kind = request.kind;
    const auto cursor = request.cursor;
    request = {};
    request.version = TU_HARDWARE_VERSION;
    request.bytes = sizeof(request);
    request.kind = kind;
    request.generation = 1;
    request.cursor = cursor;
    const auto& discovery = pci::platform_discovery();
    request.total = kind == TU_HARDWARE_CPU ? smp::online_count() : discovery.inventory.count;
    if (cursor > request.total)
        return -TU_EINVAL;
    request.status = kind == TU_HARDWARE_CPU || discovery.state == pci::DiscoveryState::complete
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
