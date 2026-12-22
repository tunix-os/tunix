// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_controller_survey.hpp>
#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/pci.hpp>
#include <kernel/debug.hpp>

#if TUNIX_DIAGNOSTIC_BOOT
namespace kernel::device {
void survey_controller_configuration(const pci::Inventory& inventory, size_t index,
                                     pci::Config config, const iommu::ReservedMemory* reservations,
                                     size_t count) {
    const auto& f = inventory.functions[index];
    intel_gop::report_configuration(inventory, index, config, reservations, count);
    const auto a = f.address;

    // Capability presence is not evidence that its requester mechanisms are
    // disabled. Capture the native controls; Linux's later settings are not proof.
    const struct {
        pci::Capability type;
        unsigned offset;
    } controls[] = {{pci::ats, 6}, {pci::pasid, 6}, {pci::pri, 4}, {pci::sriov, 8}, {pci::ari, 6}};

    for (const auto& c : controls) {
        const auto cap = f.capabilities[c.type];
        uint32_t value;
        if (cap && config.read(config.context, a, cap + c.offset, 2, value))
            KLOG(info, "handoff", "%u:%u:%u.%u capability=%u control=%x", uint64_t(a.segment),
                 uint64_t(a.bus), uint64_t(a.device), uint64_t(a.function), uint64_t(c.type),
                 uint64_t(value));
    }
    uint32_t command, power = 0;
    if (!config.read(config.context, a, 4, 2, command) ||
        (f.capabilities[pci::pm] &&
         !config.read(config.context, a, f.capabilities[pci::pm] + 4, 2, power)))
        return;
    KLOG(info, "handoff", "%u:%u:%u.%u identity=%x:%x command=%x PMCSR=%x", uint64_t(a.segment),
         uint64_t(a.bus), uint64_t(a.device), uint64_t(a.function), uint64_t(f.vendor),
         uint64_t(f.device_id), uint64_t(command), uint64_t(power));
    // An observational pass must leave the BAR available for the later
    // owner. The controller driver reads live MMIO after routed acquisition.
    uint64_t address, bytes;
    const auto cls = f.class_revision >> 8;
    if ((cls == 0x010802 || cls == 0x0c0330) && pci::assigned_memory_bar(f, 0, address) &&
        pci::bootstrap_bar_span(config, f, 0, 4096, bytes))
        KLOG(info, "handoff", "controller class=%x BAR0=%x bootstrap bytes=%u", uint64_t(cls),
             address, bytes);
}
}
#endif
