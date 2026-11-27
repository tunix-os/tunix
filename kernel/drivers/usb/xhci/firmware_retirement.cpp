#include <kernel/usb/xhci_retirement.hpp>
#if TUNIX_HARDWARE_SURVEY
#include <kernel/clock.hpp>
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
    static usb::xhci::Protocols protocols; // Single BSP boot worker.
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

const char* retire_halted_xhci(uint64_t address, uint64_t base, unsigned bytes, uint16_t requester,
                               uint16_t msi, uint16_t msix, uint16_t pcie, bool boot_controller) {
    auto mmio = memory::map_device({base}, bytes / 4096);
    auto cfg = memory::map_device({address}, 1);
    if (!mmio.base || !cfg.base) {
        if ((mmio.base && !memory::unmap_device(mmio)) || (cfg.base && !memory::unmap_device(cfg)))
            debug::panic("handoff", "partial endpoint mapping retirement failed");
        return "mapping";
    }
    device::ControllerControl io{{mmio.base, bytes,
                                  [](void* p, uint32_t at, uint32_t& value) {
                                      value =
                                          *reinterpret_cast<volatile uint32_t*>(uintptr_t(p) + at);
                                      return true;
                                  }},
                                 [](void* p, uint32_t at, uint32_t value) {
                                     *reinterpret_cast<volatile uint32_t*>(uintptr_t(p) + at) =
                                         value;
                                     return true;
                                 },
                                 [](void*) { return clock::now(); },
                                 [](void*) { thread::sleep_until(clock::now() + 100000); }};
    device::XhciState snapshot{};
    device::ControllerStop stop;
    bool okay = device::inspect_xhci(io.registers, snapshot) && snapshot.legacy &&
                (!boot_controller || (snapshot.version_length >> 16) == 0x110);
    if (okay)
        okay = device::claim_halted_xhci(io, stop);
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
    if (okay &&
        (!update(msix + 2, 0x8000, 0x4000) || !update(msi + 2, 1, 0) || !update(4, 4, 1u << 10)))
        debug::panic("handoff", "USB PCI retirement incomplete");
    if (okay) {
        const uint64_t deadline = clock::now() + 1000000000ull;
        while ((*reinterpret_cast<volatile uint16_t*>(uintptr_t(cfg.base) + pcie + 10) &
                (1u << 5)) != 0) {
            if (clock::now() >= deadline)
                debug::panic("handoff", "USB PCI transactions did not drain");
            thread::sleep_until(clock::now() + 100000);
        }
    }
    if (okay && boot_controller)
        inspect_ports(io.registers);
    if (!memory::unmap_device(cfg) || !memory::unmap_device(mmio))
        debug::panic("handoff", "endpoint mapping retirement failed");
    return okay ? nullptr : "controller still in use or legacy state changed";
}
}
#endif
