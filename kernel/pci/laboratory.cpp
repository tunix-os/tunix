#include <kernel/pci_laboratory.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
using namespace device;
constexpr uint16_t root_parent = UINT16_MAX;

struct Acquisition {
    BarProbe probe;
    ResourceToken known_bar;
    bool hardware_published;
};

Acquisition acquisitions[8];
size_t probe_count;

bool read(ConfigWriter io, const Function& f, uint16_t offset, unsigned width, uint32_t& value) {
    return io.config.read(io.config.context, f.address, offset, width, value);
}

bool quiesce_fixture(ConfigWriter io, const Function& f, size_t index, uint64_t owner,
                     Acquisition& acquisition) {
    const uint64_t requester =
        (uint64_t(f.address.bus) << 8) | (f.address.device << 3) | f.address.function;
    if (!reserve_ownership({SpaceKind::configuration, f.address.segment},
                           {requester, requester + 1}, owner)) {
        return false;
    }
    if (TUNIX_ACPI_HARDWARE && f.vendor != 0x1234) {
        // pci-testdev's optional BAR has a runner-configurable size. The old
        // discovery-only fixture can probe it; live firmware needs complete
        // known extents before changing decoding. Do not infer those extents.
        KLOG(error, "pci-resource", "live-firmware acquisition needs known fixture extents");
        return false;
    }
    uint32_t command;
    if (!read(io, f, 4, 2, command)) {
        return false;
    }
    if (f.vendor == 0x1234) {
        // EDU v1 has a documented, fixed 1-MiB 32-bit register BAR. Reserve
        // that complete known extent before mapping only its first register page.
        // No firmware or kernel EDU driver exists in this explicit lab profile.
        const uint64_t base = f.bars[0] & ~15u;
        const Range registers{base, base + (1u << 20)};
        ResourceToken parent;
        if (!base || (base & ((1u << 20) - 1)) || (f.bars[0] & 15) || !(command & 2) ||
            !platform_resources().enclosing({SpaceKind::memory, 0}, registers, f.parent, parent) ||
            memory::boot_information().overlaps_module({registers.begin, registers.end}) ||
            !reserve_platform_resource(index, SpaceKind::memory, registers, owner,
                                       acquisition.known_bar)) {
            return false;
        }
        auto mapping = memory::map_device({base}, 1);
        if (!mapping.base) {
            return false;
        }
        auto* words = static_cast<volatile uint32_t*>(mapping.base);
        const bool idle = words[0] == 0x010000ed && words[0x20 / 4] == 0 && words[0x24 / 4] == 0 &&
                          words[0x98 / 4] == 0;
        if (!memory::unmap_device(mapping)) {
            debug::panic("pci-resource", "EDU register mapping retirement failed");
        }
        uint32_t control = 0;
        const auto msi = f.capabilities[Capability::msi];
        if (!idle || !msi || !read(io, f, msi + 2, 2, control) || (control & 1)) {
            return false;
        }
    }
    // pci-testdev has no DMA engine or interrupt source. EDU's running state
    // was read above while exclusively owned. BME clear is only the final gate,
    // never the evidence that outstanding DMA has drained.
    if (command & 4) {
        acquisition.hardware_published = true;
        if (!io.write(io.config.context, f.address, 4, 2, command & ~4u)) {
            return false;
        }
    }
    uint32_t observed;
    return read(io, f, 4, 2, observed) && observed == (command & ~4u);
}

}

bool claim_q35_controller(const Inventory& inventory, size_t index, uint64_t base, uint64_t bytes) {
    if (index >= inventory.count || !bytes || bytes > UINT64_MAX - base) {
        return false;
    }
    ResourceToken token;
    return reserve_platform_resource(index, SpaceKind::memory, {base, base + bytes}, index + 2,
                                     token);
}

bool prepare_q35_resources(const acpi::Ecam&) {
    return platform_resources().ready();
}

bool acquire_q35_resources(ConfigWriter io, const Inventory& inventory, const acpi::Ecam& ecam) {
    if (!platform_resources().ready() || probe_count) {
        return false;
    }
    // Verify negative admission against the actual boot catalog, without writes
    // or inserting temporary nodes. Parent selection tests nested exclusions.
    const auto rejects = [](Space space, Range range, uint16_t bridge) {
        return platform_resources().conflicts(space, range, bridge);
    };
    const auto& framebuffer = memory::boot_information().framebuffer();
    const uint64_t display = framebuffer.bytes ? framebuffer.address : 0xb8000;
    if (!rejects({SpaceKind::memory, 0}, {0x200000, 0x201000}, root_parent) ||
        !rejects({SpaceKind::memory, 0}, {ecam.base, ecam.base + 4096}, root_parent) ||
        !rejects({SpaceKind::memory, 0}, {display, display + 1}, root_parent)) {
        return false;
    }
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        // These explicit emulator fixtures have no firmware driver and no
        // autonomous DMA at reset. We never probe storage/network/display BARs.
        if (!((f.vendor == 0x1234 && f.device_id == 0x11e8) ||
              (f.vendor == 0x1b36 && f.device_id == 5))) {
            continue;
        }
        if (probe_count == 8) {
            return false;
        }
        auto& acquisition = acquisitions[probe_count++];
        auto& probe = acquisition.probe;
        if (!quiesce_fixture(io, f, i, i + 2, acquisition)) {
            KLOG(error, "pci-resource", "fixture quiescence not established; ownership retained");
            return false;
        }
        acquisition.hardware_published = true;
        const auto error = probe_quiescent(io, f.address, probe);
        if (error != ProbeError::none) {
            KLOG(error, "pci-resource", "BAR probe failed code=%u published=%u uncertain=%u",
                 uint64_t(error), uint64_t(probe.published), uint64_t(probe.uncertain));
            return false; // Retain the entire catalog, including uncertainty.
        }
        for (size_t b = 0; b < probe.count; ++b) {
            const auto& bar = probe.bars[b];
            ResourceToken parent;
            Space space{bar.io ? SpaceKind::io : SpaceKind::memory, 0};
            const auto& boot = memory::boot_information();
            bool claimed = false;
            if (acquisition.known_bar.node) {
                Resource existing;
                claimed = probe.count == 1 && bar.index == 0 && !bar.wide &&
                          platform_resources().inspect(acquisition.known_bar, existing) &&
                          existing.space == space && existing.range.begin == bar.range.begin &&
                          existing.range.end == bar.range.end;
            } else {
                claimed =
                    (bar.io || (!boot.overlaps_module({bar.range.begin, bar.range.end}) &&
                                !boot.overlaps_framebuffer({bar.range.begin, bar.range.end}))) &&
                    reserve_platform_resource(i, space.kind, bar.range, i + 2, parent);
            }
            if (!claimed) {
                KLOG(error, "pci-resource", "BAR extent rejected; device remains disabled");
                return false;
            }
            if (reserve_ownership(space, bar.range, 0)) {
                return false; // Late AML must not reopen an assigned device BAR.
            }
            if (!rejects(space, bar.range, f.parent)) {
                return false;
            }
            console::printf("pci: BAR %x:%x:%x.%x index=%u begin=%x end=%x io=%u wide=%u\n",
                            uint64_t(f.address.segment), uint64_t(f.address.bus),
                            uint64_t(f.address.device), uint64_t(f.address.function),
                            uint64_t(bar.index), bar.range.begin, bar.range.end, uint64_t(bar.io),
                            uint64_t(bar.wide));
        }
        if (!restore_decoding(io, probe)) {
            return false;
        }
    }
    if (!probe_count) {
        return false;
    }
    console::write("pci: fixture quiescence verified; no DMA or IRQ activation\n");
    console::write("pci: resource conflicts RAM/ECAM/display/BAR rejected\n");
    console::printf("pci: Q35 resources claimed=%u devices=%u BAR save/restore verified BME=off\n",
                    uint64_t(platform_resources().count()), uint64_t(probe_count));
    return true;
}
}
