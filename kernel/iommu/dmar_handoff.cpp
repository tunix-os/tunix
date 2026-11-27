#include <kernel/dmar_handoff.hpp>
#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/drivers/rtl8169.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/acpi.hpp>
#include <kernel/thread.hpp>
#include <kernel/usb/xhci.hpp>
#include <kernel/nvme.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include "../firmware/pci_inventory.hpp"

namespace kernel::platform::azw_n100 {
namespace {
using namespace iommu;

struct Work {
    pci::Config config{};
    const pci::Inventory* inventory = nullptr;
    uint64_t epoch = 0;
    bool claimed = false, stopped = false, attempted = false, published = false;
    bool verified = false;
    GraphicsSnapshot gpu{};
    GraphicsHostSnapshot host{};
    ReservedMemory graphics{};
    device::ControllerStop controllers[20]{};

    struct Extent {
        device::SpaceKind kind;
        uint64_t begin, end;
    } extents[64]{};

    size_t extent_count = 0;
};

constinit Work work;

bool read(const pci::Function& f, unsigned offset, unsigned width, uint32_t& value) {
    return work.config.read(work.config.context, f.address, offset, width, value);
}

// Private configuration writer: called only after whole-platform claims and AML
// quiescence. Never write the adjacent status word, including its W1C bits.
bool write16(const pci::Function& f, unsigned offset, uint16_t value) {
    const auto& io = acpi::platform().io;
    const auto* allocation =
        pci::ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
    uint64_t physical;
    if (!allocation || !pci::ecam_address(*allocation, f.address, offset, 2, physical))
        return false;
    const auto map = memory::map_device({physical & ~4095ull}, 1);
    if (!map.base)
        return false;
    auto* reg = reinterpret_cast<volatile uint16_t*>(reinterpret_cast<uintptr_t>(map.base) +
                                                     (physical & 4095));
    work.published = true;
    *reg = value;
    const bool okay = *reg == value;
    return memory::unmap_device(map) && okay;
}

bool claim(device::SpaceKind kind, uint64_t begin, uint64_t bytes) {
    if (!bytes || !begin || begin > UINT64_MAX - bytes || work.extent_count == 64)
        return false;
    const auto end = begin + bytes;
    for (size_t i = 0; i < work.extent_count; ++i) {
        const auto& e = work.extents[i];
        if (kind == e.kind && begin < e.end && e.begin < end)
            return false;
    }
    if (kind == device::SpaceKind::memory) {
        const auto& boot = memory::boot_information();
        if (boot.overlaps_module({begin, end}))
            return false;
        const auto overlaps = [&](uint64_t base, uint64_t length) {
            return length && base <= UINT64_MAX - length && begin < base + length && base < end;
        };
        const auto& platform = acpi::platform();
        if (overlaps(platform.local_apic_address, 4096))
            return false;
        for (size_t i = 0; i < platform.io_apic_count; ++i)
            if (overlaps(platform.io_apics[i].address, 4096))
                return false;
        for (size_t i = 0; i < platform.hpet_count; ++i)
            if (overlaps(platform.hpets[i].registers.address, 4096))
                return false;
        for (size_t i = 0; i < platform.io.ecam_count; ++i) {
            uint64_t first, last;
            if (!pci::ecam_bounds(platform.io.ecam[i], first, last) ||
                overlaps(first, last - first))
                return false;
        }
        for (size_t i = 0; i < platform.io.dmar.count; ++i) {
            const auto& record = platform.io.dmar.records[i];
            if (record.type != 0)
                continue;
            const auto* p = platform.io.dmar.bytes + record.offset;
            uint64_t base = 0;
            for (unsigned b = 0; b < 8; ++b)
                base |= uint64_t(p[8 + b]) << (b * 8);
            if (p[5] > 8 || overlaps(base, 4096ull << p[5]))
                return false;
        }
        for (size_t n = 0; n < boot.region_count(); ++n) {
            uint32_t type;
            const auto r = boot.region(n, type);
            if ((type == 1 || type == 3 || type == 4) && begin < r.end && r.begin < end)
                return false;
        }
    }
    // Deliberately retain boot-firmware ownership. There is no resource release,
    // reset/reuse claim or userspace grant in this initial board provider.
    if (!device::reserve_ownership({kind, 0}, {begin, end}, 0))
        return false;
    work.extents[work.extent_count++] = {kind, begin, end};
    return true;
}

bool claim_function(const pci::Function& f, const Device& d) {
    if (!device::reserve_ownership({device::SpaceKind::configuration, 0},
                                   {d.requester, uint64_t(d.requester) + 1}, 0))
        return false;
    for (unsigned b = 0; b < 6; ++b) {
        uint32_t raw;
        if (b >= ((f.header & 0x7f) == 1 ? 2u : 6u))
            break;
        if (!read(f, 0x10 + b * 4, 4, raw) || raw != f.bars[b])
            return false;
        const auto bytes = d.bar_bytes[b];
        if (!bytes) {
            if (raw)
                return false;
            continue;
        }
        const bool io = raw & 1;
        const bool wide = !io && (raw & 6) == 4;
        uint64_t base = raw & (io ? ~3u : ~15u);
        if (!io && (raw & 6) && !wide)
            return false;
        if (wide) {
            uint32_t high;
            if (b == 5 || d.bar_bytes[b + 1] || !read(f, 0x14 + b * 4, 4, high) ||
                high != f.bars[b + 1])
                return false;
            base |= uint64_t(high) << 32;
            ++b;
        }
        if (!base && d.kind == Kind::sleeping_lpss) {
            uint32_t command, power;
            if (!f.capabilities[pci::pm] || !read(f, 4, 2, command) ||
                !read(f, f.capabilities[pci::pm] + 4, 2, power) ||
                !sleeping_unassigned_bar(f, command, power, base))
                return false;
            KLOG(info, "n100-handoff", "RID=%x BAR unassigned; D3hot/decode-off retained",
                 uint64_t(d.requester));
            continue;
        }
        if (!base || (base & (bytes - 1)) || (io && base + bytes > 65536) ||
            !claim(io ? device::SpaceKind::io : device::SpaceKind::memory, base, bytes))
            return false;
    }
    return true;
}

bool disabled_extensions(const pci::Function& f) {
    const struct {
        pci::Capability cap;
        unsigned offset;
        uint32_t enable;
    } controls[] = {{pci::ats, 6, 1u << 15},
                    {pci::pasid, 6, 1},
                    {pci::pri, 4, 1},
                    {pci::sriov, 8, 1},
                    {pci::ari, 6, 3}};

    for (const auto& c : controls) {
        if (!f.capabilities[c.cap])
            continue;
        uint32_t value;
        if (!read(f, f.capabilities[c.cap] + c.offset, 2, value) || value == 0xffff ||
            (value & c.enable))
            return false;
    }
    return true;
}

bool review(void*, const pci::Function& f, const Scope& scope, const ReservedMemory* ranges,
            size_t count) {
    const auto* d = profile(f);
    if (!work.claimed || !d || scope.vendor != Vendor::intel || scope.segment ||
        !disabled_extensions(f) || pci::platform_catalog().epoch != work.epoch)
        return false;
    uint32_t command;
    if (!read(f, 4, 2, command))
        return false;
    if (d->kind == Kind::graphics)
        return count == 1 && ranges[0].begin == work.graphics.begin &&
               ranges[0].end == work.graphics.end && (command & 7) == 7;
    if (count)
        return false;
    if (d->kind == Kind::sleeping_lpss) {
        uint32_t power;
        if (!f.capabilities[pci::pm] || !read(f, f.capabilities[pci::pm] + 4, 2, power) ||
            (power & 3) != 3 || (command & 3))
            return false;
    }
    if ((d->kind == Kind::inactive || (d->kind == Kind::nic && !TUNIX_N100_NIC)) && (command & 4))
        return false;
    return !work.stopped || d->kind == Kind::host || !(command & 4);
}

bool fixed_master(void*, const pci::Function& f) {
    // Host/DRAM configuration function, not a programmable DMA engine. It gets
    // no IOMMU context even though its command register reports BME. Unexpected
    // traffic using this RID is blocked and fatal under the board qualification.
    uint32_t command;
    return work.stopped && read(f, 4, 2, command) && configuration_host_master(f, command);
}

bool mask_interrupts(const pci::Function& f) {
    uint32_t control;
    if (const auto cap = f.capabilities[pci::msix]) {
        if (!read(f, cap + 2, 2, control) ||
            !write16(f, cap + 2, (control | (1u << 14)) & ~(1u << 15)))
            return false;
    }
    if (const auto cap = f.capabilities[pci::msi]) {
        if (!read(f, cap + 2, 2, control) || !write16(f, cap + 2, control & ~1u))
            return false;
    }
    uint32_t pin;
    if (!read(f, 0x3d, 1, pin) || pin > 4)
        return false;
    if (pin && (!read(f, 4, 2, control) || !write16(f, 4, control | (1u << 10))))
        return false;
    return true;
}

bool stop_function(size_t index, const pci::Function& f, const Device& d) {
    if (d.kind == Kind::host)
        return true;
    if (!mask_interrupts(f))
        return false;
    if (d.kind == Kind::graphics)
        return true;
    if (d.kind == Kind::xhci || d.kind == Kind::nvme) {
        uint32_t command, power;
        if (!read(f, 4, 2, command) || !(command & 2) || !f.capabilities[pci::pm] ||
            !read(f, f.capabilities[pci::pm] + 4, 2, power) || (power & 3) || (f.bars[0] & 15) != 4)
            return false;
        const auto base = (uint64_t(f.bars[1]) << 32) | (f.bars[0] & ~15u);
        const auto map = memory::map_device({base}, d.bar_bytes[0] / 4096);
        if (!map.base)
            return false;
        device::ControllerControl io{
            {map.base, d.bar_bytes[0],
             [](void* p, uint32_t o, uint32_t& v) {
                 v = *reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uintptr_t>(p) + o);
                 return true;
             }},
            [](void* p, uint32_t o, uint32_t v) {
                work.published = true;
                *reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uintptr_t>(p) + o) = v;
                return true;
            },
            [](void*) { return clock::now(); },
            [](void*) { thread::sleep_until(clock::now() + 100000); }};
        const bool okay = d.kind == Kind::xhci ? device::stop_xhci(io, work.controllers[index])
                                               : device::stop_nvme(io, work.controllers[index]);
        if (!memory::unmap_device(map) || !okay) {
            KLOG(error, "n100-handoff", "controller stop failed RID=%x error=%u status=%x",
                 uint64_t(d.requester), uint64_t(work.controllers[index].error),
                 uint64_t(work.controllers[index].last_status));
            return false;
        }
    }
    if (d.kind == Kind::nic && TUNIX_N100_NIC) {
        // The whole platform already owns this exact BAR and has masked PCI
        // message delivery. Stop the MAC before containing the endpoint's BME.
        if (f.class_revision != 0x02000015 || (f.bars[2] & 15) != 4)
            return false;
        const auto base = (uint64_t(f.bars[3]) << 32) | (f.bars[2] & ~15u);
        uint32_t command = UINT32_MAX, power = UINT32_MAX;
        if (!f.capabilities[pci::pm] || !read(f, 4, 2, command) ||
            !read(f, f.capabilities[pci::pm] + 4, 2, power))
            return false;
        KLOG(info, "n100-handoff", "Realtek command=%x PMCSR=%x BAR2=%x", uint64_t(command),
             uint64_t(power), base);
        uint16_t decoding;
        if (!nic_decode_command(f, command, power, decoding) ||
            (decoding != command && !write16(f, 4, decoding)))
            return false;
        const auto map = memory::map_device({base}, 1);
        if (!map.base)
            return false;
        auto io = device::rtl8169::mmio(map.base);

        struct Context {
            device::rtl8169::Io underlying;
            unsigned last_offset = 0, last_width = 0;
            uint32_t last_value = 0;
        } context{io};

        io.context = &context;
        io.read = [](void* p, unsigned o, unsigned w, uint32_t& v) {
            auto& state = *static_cast<Context*>(p);
            state.last_offset = o;
            state.last_width = w;
            v = UINT32_MAX;
            const bool okay = state.underlying.read(state.underlying.context, o, w, v);
            state.last_value = v;
            return okay;
        };
        io.write = [](void* p, unsigned o, unsigned w, uint32_t v) {
            work.published = true;
            auto& underlying = static_cast<Context*>(p)->underlying;
            return underlying.write(underlying.context, o, w, v);
        };
        io.now = [](void*) { return clock::now(); };
        io.pause = [](void*) { thread::sleep_until(clock::now() + 100000); };
        const bool okay = device::rtl8169::stop(io, work.controllers[index]);
        if (!memory::unmap_device(map) || !okay) {
            KLOG(error, "n100-handoff", "Realtek last read register=%x width=%u value=%x",
                 uint64_t(context.last_offset), uint64_t(context.last_width),
                 uint64_t(context.last_value));
            KLOG(error, "n100-handoff", "Realtek stop failed error=%u status=%x",
                 uint64_t(work.controllers[index].error),
                 uint64_t(work.controllers[index].last_status));
            return false;
        }
    }
    uint32_t command;
    if (!read(f, 4, 2, command) || !write16(f, 4, command & ~4u))
        return false;
    if (const auto cap = f.capabilities[pci::pcie]) {
        const auto deadline = clock::now() + 1000000000;
        uint32_t status;
        do {
            if (!read(f, cap + 0x0a, 2, status))
                return false;
            if (!(status & (1u << 5)))
                break;
            if (clock::now() >= deadline)
                return false;
            thread::sleep_until(clock::now() + 1000000);
        } while (true);
    }
    KLOG(info, "n100-handoff", "contained RID=%x kind=%u", uint64_t(d.requester), uint64_t(d.kind));
    return true;
}

bool stop_platform_sources() {
    // HPET may be rejected as a timebase on this stepping; it still must not
    // emit firmware FSB messages when interrupt remapping becomes active.
    for (size_t i = 0; i < acpi::platform().hpet_count; ++i) {
        const auto& h = acpi::platform().hpets[i];
        KLOG(info, "n100-handoff", "checking HPET base=%x space=%u", h.registers.address,
             uint64_t(h.registers.space));
        if (h.registers.space || (h.registers.address & 4095))
            return false;
        const auto map = memory::map_device({h.registers.address}, 1);
        if (!map.base) {
            KLOG(error, "n100-handoff", "HPET mapping refused");
            return false;
        }
        device::ControllerStop result;
        const device::ControllerControl io{{map.base, 4096,
                                            [](void* p, uint32_t offset, uint32_t& value) {
                                                value = *reinterpret_cast<volatile uint32_t*>(
                                                    reinterpret_cast<uintptr_t>(p) + offset);
                                                return true;
                                            }},
                                           [](void* p, uint32_t offset, uint32_t value) {
                                               work.published = true;
                                               *reinterpret_cast<volatile uint32_t*>(
                                                   reinterpret_cast<uintptr_t>(p) + offset) = value;
                                               return true;
                                           },
                                           nullptr,
                                           nullptr};
        const bool okay = device::stop_hpet_interrupts(io, result);
        KLOG(info, "n100-handoff", "HPET interrupt containment=%u error=%u last-config=%x",
             uint64_t(okay), uint64_t(result.error), uint64_t(result.last_status));
        if (!memory::unmap_device(map) || !okay)
            return false;
    }
    return true;
}
}

bool prepare_handoff(iommu::TakeoverPlan& plan, pci::Config config) {
    if (work.attempted)
        return false;
    work.attempted = true;
    const auto& inventory = pci::platform_inventory();
    if (!memory::boot_information().efi() || !matches_inventory(inventory) ||
        pci::platform_discovery().state != pci::DiscoveryState::complete ||
        !pci::platform_catalog().epoch || !acpi::pause_runtime_delivery())
        return false;
    work.config = config;
    work.inventory = &inventory;
    work.epoch = pci::platform_catalog().epoch;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (!claim_function(f, *profile(f))) {
            KLOG(error, "n100-handoff", "resource claim refused RID=%x",
                 uint64_t(profile(f)->requester));
            KLOG(error, "n100-handoff", "BARs %x %x %x %x %x %x", uint64_t(f.bars[0]),
                 uint64_t(f.bars[1]), uint64_t(f.bars[2]), uint64_t(f.bars[3]), uint64_t(f.bars[4]),
                 uint64_t(f.bars[5]));
            return false;
        }
    }
    if (!qualify_graphics(config, inventory, work.gpu, work.host, work.graphics))
        return false;
    for (size_t i = 0; i < work.extent_count; ++i) {
        const auto& e = work.extents[i];
        if (e.kind == device::SpaceKind::memory && e.begin < work.graphics.end &&
            work.graphics.begin < e.end)
            return false;
    }
    work.claimed = true;
    if (!plan.prepare_physical(acpi::platform().io, pci::platform_discovery(),
                               pci::platform_catalog(), config, {nullptr, review, fixed_master}) ||
        plan.count() != 2)
        return false;
    KLOG(warning, "n100-handoff",
         "board qualification: firmware opt-in absent; unexpected DMA is fatal");
    // Stop leaf controllers before closing their upstream bridges. No provider
    // releases old firmware backing or offers these devices to userspace.
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < inventory.count; ++i) {
            const auto& f = inventory.functions[i];
            const auto& d = *profile(f);
            if ((d.kind == Kind::bridge) != bool(pass))
                continue;
            if (!stop_function(i, f, d)) {
                KLOG(error, "n100-handoff", "containment failed RID=%x", uint64_t(d.requester));
                return false;
            }
        }
    }
    if (!stop_platform_sources()) {
        KLOG(error, "n100-handoff", "platform interrupt-source containment failed");
        return false;
    }
    KLOG(info, "n100-handoff", "platform interrupt sources quiet; verifying whole units");
    work.stopped = true;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (profile(f)->kind != Kind::host)
            continue;
        uint32_t command = UINT32_MAX;
        read(f, 4, 2, command);
        KLOG(info, "n100-handoff", "host command=%x discovered=%x class/revision=%x",
             uint64_t(command), uint64_t(f.command), uint64_t(f.class_revision));
    }
    const iommu::TakeoverProvider provider{
        nullptr, [](void*, const Scope& s) { return work.stopped && s.vendor == Vendor::intel; },
        [](void*, size_t, const pci::Function&, const Scope&) { return work.stopped; }};
    for (size_t u = 0; u < plan.count(); ++u)
        if (!plan.quiesce(u, provider)) {
            const auto i = plan.failed_at();
            KLOG(error, "n100-handoff", "unit verification failed unit=%u function=%u", uint64_t(u),
                 uint64_t(i));
            if (i < inventory.count) {
                const auto& f = inventory.functions[i];
                uint32_t command = UINT32_MAX, power = UINT32_MAX;
                read(f, 4, 2, command);
                if (f.capabilities[pci::pm])
                    read(f, f.capabilities[pci::pm] + 4, 2, power);
                KLOG(error, "n100-handoff", "RID=%x class/revision=%x command=%x PMCSR=%x",
                     uint64_t(profile(f)->requester), uint64_t(f.class_revision), uint64_t(command),
                     uint64_t(power));
            }
            return false;
        }
    work.verified = true;
    if (TUNIX_NVME_BOOT) {
        for (size_t i = 0; i < inventory.count; ++i) {
            const auto& f = inventory.functions[i];
            if (profile(f)->kind == Kind::nvme &&
                !nvme::retain_readonly(i, (uint64_t(f.bars[1]) << 32) | (f.bars[0] & ~15u), 16384))
                return false;
        }
    }
    // The firmware leaves ACS disabled. Only the retained, sole-child NIC
    // port changes: require all catalog isolation controls, read back the live
    // state, then finish the boot catalog before any group registry starts.
    if (TUNIX_N100_NIC) {
        for (size_t i = 0; i < inventory.count; ++i) {
            if (profile(inventory.functions[i])->kind != Kind::nic)
                continue;
            size_t parent;
            if (!nic_upstream(inventory, i, parent))
                return false;
            const auto& bridge = inventory.functions[parent];
            const auto cap = bridge.capabilities[pci::acs];
            uint32_t acs;
            uint16_t controls;
            if (!cap || !read(bridge, cap + 4, 4, acs) || !nic_acs_control(acs, controls) ||
                !write16(bridge, cap + 6, controls))
                return false;
            KLOG(info, "n100-handoff", "NIC upstream ACS enabled controls=%x",
                 uint64_t((acs >> 16) | 0x1f));
        }
        if (!pci::finalize_boot_catalog(config))
            return false;
    }
    // Transfer the already-claimed, halted controller extents to the kernel
    // diagnostic only after every requester in both units passed verification.
    if ((TUNIX_USB_START_TEST || TUNIX_USB_BOOT)) {
        for (size_t i = 0; i < inventory.count; ++i) {
            const auto& f = inventory.functions[i];
            if (profile(f)->kind == Kind::xhci &&
                !usb::xhci::retain(i, (uint64_t(f.bars[1]) << 32) | (f.bars[0] & ~15u), 65536))
                return false;
        }
    }
    KLOG(info, "n100-handoff", "whole platform retained; graphics-only DMA mappings prepared");
    return true;
}

bool retained_nic(size_t index, uint64_t bar, size_t bytes) {
    if (!work.verified || !work.claimed || !work.stopped || !work.inventory ||
        index >= work.inventory->count || !bar || bytes != 4096 || (bar & 4095))
        return false;
    const auto& f = work.inventory->functions[index];
    const auto* d = profile(f);
    if (!d || d->kind != Kind::nic || f.class_revision != 0x02000015 ||
        work.controllers[index].state != device::StopState::stopped || (f.bars[2] & 15) != 4 ||
        ((uint64_t(f.bars[3]) << 32) | (f.bars[2] & ~15u)) != bar)
        return false;
    // claim_function covered every assigned aperture before any controller
    // write. The board retains that ownership for the entire boot lifetime.
    for (size_t n = 0; n < work.extent_count; ++n)
        if (work.extents[n].kind == device::SpaceKind::memory && work.extents[n].begin == bar &&
            work.extents[n].end == bar + bytes)
            return true;
    return false;
}

bool retained_nvme(size_t index, uint64_t bar, size_t bytes) {
    if (!work.verified || !work.claimed || !work.stopped || !work.inventory ||
        index >= work.inventory->count || bytes != 16384 || !bar || (bar & 4095))
        return false;
    const auto& f = work.inventory->functions[index];
    const auto* d = profile(f);
    if (!d || d->kind != Kind::nvme || !f.capabilities[pci::msix] || (f.bars[0] & 15) != 4 ||
        ((uint64_t(f.bars[1]) << 32) | (f.bars[0] & ~15u)) != bar)
        return false;
    for (size_t i = 0; i < work.extent_count; ++i)
        if (work.extents[i].kind == device::SpaceKind::memory && work.extents[i].begin == bar &&
            work.extents[i].end == bar + bytes)
            return true;
    return false;
}

namespace {
bool enable_upstream(size_t index, iommu::Engine& engine, const iommu::Domain& domain, Kind kind) {
    // Endpoint DMA tables are installed before upstream forwarding. A bridge's
    // forwarding permission is separate from its child's BME authority.
    size_t parent;
    if (!work.verified || !work.inventory || !domain.attached || !domain.tables ||
        engine.vendor() != iommu::Vendor::intel ||
        !engine.covers(work.epoch, 0, domain.requester) ||
        !device_upstream(*work.inventory, index, kind, parent) ||
        domain.requester != profile(work.inventory->functions[index])->requester ||
        !pci::verify_catalog_path(pci::platform_catalog(), *work.inventory, work.config, work.epoch,
                                  index + 1))
        return false;
    const auto& f = work.inventory->functions[index];
    const auto& bridge = work.inventory->functions[parent];
    const bool retained =
        kind == Kind::nic
            ? retained_nic(index, (uint64_t(f.bars[3]) << 32) | (f.bars[2] & ~15u), 4096)
            : retained_nvme(index, (uint64_t(f.bars[1]) << 32) | (f.bars[0] & ~15u), 16384);
    if (kind == Kind::nic) {
        uint32_t acs;
        if (!bridge.capabilities[pci::acs] ||
            !read(bridge, bridge.capabilities[pci::acs] + 4, 4, acs) || (acs & 0x1d) != 0x1d ||
            ((acs >> 16) & 0x1d) != 0x1d)
            return false;
    }
    uint32_t endpoint_command, bridge_command;
    if (!retained || !disabled_extensions(bridge) || !read(f, 4, 2, endpoint_command) ||
        (endpoint_command & 4) || !read(bridge, 4, 2, bridge_command) || !(bridge_command & 2) ||
        (!(bridge_command & 4) && !write16(bridge, 4, bridge_command | 4u)))
        return false;
    KLOG(info, "n100-handoff", "upstream enabled RID=%x command=%x protected-requester=%x",
         uint64_t(profile(bridge)->requester), uint64_t(bridge_command | 4u),
         uint64_t(domain.requester));
    return true;
}
}

bool enable_nvme_upstream(size_t index, iommu::Engine& engine, const iommu::Domain& domain) {
    return enable_upstream(index, engine, domain, Kind::nvme);
}

bool enable_nic_upstream(size_t index, iommu::Engine& engine, const iommu::Domain& domain) {
    return enable_upstream(index, engine, domain, Kind::nic);
}

}
