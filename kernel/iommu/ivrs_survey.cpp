// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_platform.hpp>
#if TUNIX_HARDWARE_SURVEY
#include <kernel/debug.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/pci_transport.hpp>

namespace kernel::iommu {
void survey_amd_units() {
    const auto& fw = acpi::platform().io;
    if (!fw.ivrs.understood || !fw.ecam_count)
        return;
    pci::EcamTransport transport{fw.ecam, fw.ecam_count};
    const pci::Config config{&transport, pci::EcamTransport::read, 4096};
    for (size_t i = 0; i < fw.ivrs.count; ++i) {
        Scope unit{};
        if (!identify_amd_unit(fw.ivrs, i, config, unit))
            continue;
        auto m = memory::map_device({unit.registers}, 1, memory::Access::read_only);
        if (!m.base)
            continue;
        const auto* regs = static_cast<const volatile uint64_t*>(m.base);
        const auto control = regs[0x18 / 8], table = regs[0], features = regs[0x30 / 8];
        KLOG(info, "survey",
             "AMD-Vi segment=%u RID=%x base=%x control=%x table=%x EFR=%x stable=%u",
             uint64_t(unit.segment), uint64_t(unit.unit_id), unit.registers, control, table,
             features, uint64_t(regs[0x18 / 8] == control && regs[0] == table));
        diagnostic::handoff_summary("AMD-Vi segment=%u RID=%x control=%x", uint64_t(unit.segment),
                                    uint64_t(unit.unit_id), control);
        if (!memory::unmap_device(m))
            debug::panic("survey", "AMD-Vi observation mapping retirement failed");
    }
    if (!transport.release())
        debug::panic("survey", "handoff configuration mapping retirement failed");
}
}
#endif
