// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_retirement.hpp>
#include <kernel/clock.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <kernel/usb/xhci_port.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::usb::xhci {
namespace {
// Read the same capability and speed tables used by normal protected startup.
// Leave PORTSC change bits intact. A connected root port can lead to a hub.
void inspect_ports(device::ControllerReader reader) {
    usb::xhci::Capability caps;
    usb::xhci::Protocols protocols;
    if (!usb::xhci::inspect(reader, caps)) {
        KLOG(warning, "handoff", "USB register layout refused");
        return;
    }
    const bool decoded = usb::xhci::protocols(reader, caps, protocols);
    KLOG(info, "handoff", "USB ports=%u slots=%u scratchpads=%u protocols=%u", uint64_t(caps.ports),
         uint64_t(caps.slots), uint64_t(caps.scratchpads), uint64_t(decoded));
    for (unsigned i = 0; i < caps.ports; ++i) {
        uint32_t status;
        if (!reader.read(reader.context, caps.operation + 0x400 + 16 * i, status) ||
            status == UINT32_MAX) {
            KLOG(warning, "handoff", "USB port %u status unavailable", uint64_t(i + 1));
            continue;
        }
        if (status & 1)
            KLOG(info, "handoff", "USB connected port=%u PORTSC=%x protocol=%u", uint64_t(i + 1),
                 uint64_t(status), uint64_t(decoded ? protocols.ports[i].major : 0));
    }
}

}

bool claim_firmware_registers(size_t index, uint64_t base, size_t& bytes) {
    const auto& inventory = pci::platform_inventory();
    if (!bytes || (bytes & 4095) || !pci::exclusive_bar_start(inventory, index, 0, base, bytes) ||
        !pci::platform_resources().owns_memory(index + 2, {base, base + bytes}))
        return false;

    // Follow only the register offsets consumed by inspect_xhci. A controller
    // advertises its first extended capability in HCCPARAMS1 and subsequent
    // capabilities by forward DWORD offsets. Reserve each extension against
    // the firmware map, bridge windows and peer BARs before reading it.
    struct Cursor {
        size_t index, span;
        uint64_t base, page;
        memory::DeviceMapping map;
    } cursor{index, bytes, base, UINT64_MAX, {}};

    device::ControllerReader reader{
        &cursor, UINT32_MAX, [](void* p, uint32_t offset, uint32_t& v) {
            auto& c = *static_cast<Cursor*>(p);
            const uint64_t page = offset & ~uint64_t(4095);
            const uint64_t end = page + 4096;
            if (end > c.span) {
                device::ResourceToken token;
                if (end > UINT32_MAX ||
                    !pci::exclusive_bar_start(pci::platform_inventory(), c.index, 0, c.base, end) ||
                    !pci::reserve_platform_resource(c.index, device::SpaceKind::memory,
                                                    {c.base + c.span, c.base + end}, c.index + 2,
                                                    token))
                    return false;
                c.span = end;
            }
            if (page != c.page) {
                if (c.map.base && !memory::unmap_device(c.map))
                    debug::panic("xhci", "capability mapping retirement failed");
                c.map = memory::map_device({c.base + page}, 1, memory::Access::read_only);
                if (!c.map.base)
                    return false;
                c.page = page;
            }
            v = *reinterpret_cast<const volatile uint32_t*>(uintptr_t(c.map.base) +
                                                            (offset & 4095));
            return true;
        }};
    device::XhciState snapshot;
    const bool okay = device::inspect_xhci(reader, snapshot);
    if (cursor.map.base && !memory::unmap_device(cursor.map))
        debug::panic("xhci", "capability mapping retirement failed");
    if (okay)
        bytes = cursor.span;
    return okay;
}

const char* retire_firmware_xhci(uint64_t address, uint64_t base, unsigned bytes,
                                 uint16_t requester, uint16_t msi, uint16_t msix, uint16_t pcie) {
    auto mmio = memory::map_device({base}, bytes / 4096);
    auto cfg = memory::map_device({address}, 1);
    if (!mmio.base || !cfg.base) {
        if ((mmio.base && !memory::unmap_device(mmio)) || (cfg.base && !memory::unmap_device(cfg)))
            debug::panic("handoff", "partial endpoint mapping retirement failed");
        return "mapping";
    }
    auto io = device::mapped_controller(mmio.base, bytes);
    device::XhciState snapshot{};
    device::ControllerStop stop;
    bool okay = device::stop_xhci(io, stop);
    if (!okay)
        device::inspect_xhci(io.registers, snapshot);
    if (!okay)
        KLOG(warning, "handoff",
             "RID=%x xHCI version=%x cmd=%x sts=%x legacy=%x legctl=%x stop-error=%u",
             uint64_t(requester), uint64_t(snapshot.version_length), uint64_t(snapshot.command),
             uint64_t(snapshot.status), uint64_t(snapshot.legacy_support),
             uint64_t(snapshot.legacy_control), uint64_t(stop.error));
    if (!okay && stop.published)
        debug::panic("handoff", "USB ownership or halt not acknowledged");

    // Touch only endpoint controls, at their native width. A halted xHC has
    // stopped fetching firmware rings. Never write into the shared switch.
    auto update = [&](uint16_t offset, uint16_t clear, uint16_t set) {
        auto* reg = reinterpret_cast<volatile uint16_t*>(uintptr_t(cfg.base) + offset);
        const uint16_t old = *reg;
        if (old == UINT16_MAX)
            return false;
        const uint16_t desired = (old & ~clear) | set;
        *reg = desired;
        return *reg == desired;
    };
    if (okay && ((msix && !update(msix + 2, 0x8000, 0x4000)) || (msi && !update(msi + 2, 1, 0)) ||
                 !update(4, 4, 1u << 10)))
        debug::panic("handoff", "USB PCI retirement incomplete");
    if (okay && pcie) {
        const uint64_t deadline = clock::now() + 1000000000ull;
        while ((*reinterpret_cast<volatile uint16_t*>(uintptr_t(cfg.base) + pcie + 10) &
                (1u << 5)) != 0) {
            if (clock::now() >= deadline)
                debug::panic("handoff", "USB PCI transactions did not drain");
            thread::sleep_until(clock::now() + 100000);
        }
    }
    if (okay && TUNIX_HARDWARE_SURVEY && bytes > 4096)
        inspect_ports(io.registers);
    if (!memory::unmap_device(cfg) || !memory::unmap_device(mmio))
        debug::panic("handoff", "endpoint mapping retirement failed");
    return okay ? nullptr : "controller still in use or legacy state changed";
}
}
