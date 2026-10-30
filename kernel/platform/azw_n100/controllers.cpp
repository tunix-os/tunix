#include <kernel/platform/azw_n100.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>

namespace kernel::device {
void survey_n100_controller(const pci::Function& f, pci::Config config) {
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
    const bool usb = f.vendor == 0x8086 && (f.device_id == 0x464e || f.device_id == 0x54ed);
    const bool nvme = f.vendor == 0x1987 && f.device_id == 0x5015;
    const bool lpss = f.vendor == 0x8086 && (f.device_id == 0x54e8 || f.device_id == 0x54e9 ||
                                             f.device_id == 0x54a8 || f.device_id == 0x54ab);
    if (!usb && !nvme && !lpss)
        return;
    uint32_t command, power = 0;
    if (!config.read(config.context, a, 4, 2, command) ||
        (f.capabilities[pci::pm] &&
         !config.read(config.context, a, f.capabilities[pci::pm] + 4, 2, power)))
        return;
    KLOG(info, "handoff", "%u:%u:%u.%u identity=%x:%x command=%x PMCSR=%x", uint64_t(a.segment),
         uint64_t(a.bus), uint64_t(a.device), uint64_t(a.function), uint64_t(f.vendor),
         uint64_t(f.device_id), uint64_t(command), uint64_t(power));
    if (!(command & 2) || (power & 3) || (f.bars[0] & 15) != 4) {
        KLOG(info, "handoff",
             "controller register survey skipped: decoding/power/BAR prerequisites");
        return;
    }
    const uint64_t base = (uint64_t(f.bars[1]) << 32) | (f.bars[0] & ~15u);
    // Reviewed assigned BAR0 sizes from the physical survey. These are no
    // substitute for acquisition/probing before a future provider writes hardware.
    const unsigned bytes = usb ? 65536 : nvme ? 16384 : 4096;
    if (!base || (base & (bytes - 1)) || base > UINT64_MAX - bytes ||
        !reserve_ownership({SpaceKind::memory, a.segment}, {base, base + bytes}, 0))
        return;
    const auto mapping = memory::map_device({base}, bytes / 4096, memory::Access::read_only);
    if (!mapping.base)
        return;
    const ControllerReader reader{
        mapping.base, bytes, [](void* p, uint32_t offset, uint32_t& value) {
            value = *reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uintptr_t>(p) + offset);
            return true;
        }};
    if (usb) {
        XhciState state;
        if (inspect_xhci(reader, state)) {
            KLOG(info, "handoff", "xHCI version/length=%x USBCMD=%x USBSTS=%x legacy-offset=%x",
                 uint64_t(state.version_length), uint64_t(state.command), uint64_t(state.status),
                 uint64_t(state.legacy));
            KLOG(info, "handoff", "xHCI legacy-support=%x legacy-control=%x",
                 uint64_t(state.legacy_support), uint64_t(state.legacy_control));
        } else {
            KLOG(warning, "handoff", "xHCI state unavailable/unsupported");
        }
    } else if (nvme) {
        NvmeState state;
        if (inspect_nvme(reader, state))
            KLOG(info, "handoff", "NVMe CAP=%x:%x VS=%x CC=%x CSTS=%x",
                 uint64_t(state.capability_high), uint64_t(state.capability_low),
                 uint64_t(state.version), uint64_t(state.command), uint64_t(state.status));
        else
            KLOG(warning, "handoff", "NVMe state unavailable/unsupported");
    } else {
        uint32_t reset, capabilities, enable = 0, channels = 0;
        reader.read(reader.context, 0x204, reset);
        reader.read(reader.context, 0x2fc, capabilities);
        if (!(capabilities & 0x100) && (reset & 4)) {
            reader.read(reader.context, 0xb98, enable);
            reader.read(reader.context, 0xba0, channels);
        }
        KLOG(info, "handoff", "LPSS reset=%x capabilities=%x DMA-enable=%x channels=%x",
             uint64_t(reset), uint64_t(capabilities), uint64_t(enable), uint64_t(channels));
    }
    if (!memory::unmap_device(mapping))
        debug::panic("handoff", "controller survey alias retirement failed");
}
}
