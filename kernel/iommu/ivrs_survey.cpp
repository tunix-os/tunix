#include <kernel/iommu_platform.hpp>
#if TUNIX_HARDWARE_SURVEY
#include <kernel/debug.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/pci_transport.hpp>

namespace kernel::iommu {
// Read the documented register banks only when the live PCI identities and
// address decoders match the captured platform. No BAR sizing, resets, legacy
// ownership requests or PCI command changes during this pre-AML snapshot.
void survey_f34_handoff() {
    const auto& fw = acpi::platform().io;
    if (!fw.ivrs.understood || !fw.ecam_count)
        return;
    pci::EcamTransport transport{fw.ecam, fw.ecam_count};
    auto read = [&](pci::Address bdf, unsigned offset, uint32_t& value) {
        return pci::EcamTransport::read(&transport, bdf, offset, 4, value);
    };
    constexpr pci::Address host{0, 0, 0, 0}, unit{0, 0, 0, 2}, usb{0, 13, 0, 0};
    uint32_t value, cap, low, high;
    if (read(host, 0, value) && value == 0x14d81022 &&
        read(unit, 0, value) && value == 0x14d91022 &&
        read(unit, 0x40, cap) && (cap & 255) == 0x0f &&
        read(unit, 0x44, low) && low == 0xf7600001 && read(unit, 0x48, high) && !high) {
        constexpr Scope scope{Vendor::amd, 0xf7600000, 0, 0, 2, 4};
        // Require the live IVHD and PCI capability to identify the same bank.
        uint64_t amd_control = UINT64_MAX, xhci_command = UINT64_MAX, xhci_status = UINT64_MAX;
        uint64_t legacy = UINT64_MAX, legacy_control = UINT64_MAX;
        bool matched = false;
        for (size_t i = 0; i < acpi::platform().io_apic_count; ++i) {
            const auto id = acpi::platform().io_apics[i].id;
            uint16_t source;
            uint8_t flags;
            if (inspect_ioapic(fw, scope, id, source, flags) == ScopeError::none) {
                matched = true;
                KLOG(info, "handoff", "I/O APIC id=%u requester=%x firmware-settings=%x",
                     uint64_t(id), uint64_t(source), uint64_t(flags));
            }
        }
        if (matched) {
            auto m = memory::map_device({scope.registers}, 1, memory::Access::read_only);
            if (m.base) {
                const auto* regs = static_cast<const volatile uint64_t*>(m.base);
                const uint64_t control = regs[0x18 / 8], table = regs[0], efr = regs[0x30 / 8];
                amd_control = control;
                KLOG(info, "handoff", "AMD-Vi control=%x device-table=%x EFR=%x stable=%u",
                     control, table, efr, uint64_t(regs[0x18 / 8] == control && regs[0] == table));
                if (!memory::unmap_device(m))
                    debug::panic("survey", "AMD-Vi observation mapping retirement failed");
            } else {
                KLOG(warning, "handoff", "AMD-Vi register mapping unavailable");
            }
        }
        uint32_t command;
        if (read(usb, 0, value) && value == 0x43f71022 &&
            read(usb, 0x2c, value) && value == 0x11421b21 &&
            read(usb, 4, command) && read(usb, 0x10, low) && read(usb, 0x14, high)) {
            KLOG(info, "handoff", "xHCI 0d:00.0 command=%x BAR0=%x high=%x",
                 uint64_t(command & 0xffff), uint64_t(low), uint64_t(high));
            if ((command & 2) && low == 0xf6b00004 && !high) {
                auto m = memory::map_device({0xf6b00000}, 1, memory::Access::read_only);
                if (m.base) {
                    const auto* regs = static_cast<const volatile uint32_t*>(m.base);
                    const uint32_t header = regs[0], offset = header & 255;
                    if ((header >> 16) == 0x110 && offset >= 0x20 && !(offset & 3)) {
                        xhci_command = regs[offset / 4];
                        xhci_status = regs[offset / 4 + 1];
                        KLOG(info, "handoff", "xHCI USBCMD=%x USBSTS=%x HCCPARAMS1=%x",
                             xhci_command, xhci_status,
                             uint64_t(regs[4]));
                        // Follow only forward links resident in this reviewed page.
                        for (unsigned at = (regs[4] >> 16) * 4; at >= 0x20 && at <= 4088;) {
                            const uint32_t ext = regs[at / 4];
                            if ((ext & 255) == 1) {
                                legacy = ext;
                                legacy_control = regs[at / 4 + 1];
                                KLOG(info, "handoff", "xHCI USBLEGSUP=%x USBLEGCTLSTS=%x",
                                     legacy, legacy_control);
                                break;
                            }
                            const unsigned step = ((ext >> 8) & 255) * 4;
                            if (!step)
                                break;
                            at += step;
                        }
                    }
                    if (!memory::unmap_device(m))
                        debug::panic("survey", "xHCI observation mapping retirement failed");
                }
            }
        }
        diagnostic::handoff_summary("F34 IOMMUctl=%x xHCI cmd=%x sts=%x legacy=%x legctl=%x",
                                    amd_control, xhci_command, xhci_status, legacy, legacy_control);
    }
    if (!transport.release())
        debug::panic("survey", "handoff configuration mapping retirement failed");
}
}
#endif
