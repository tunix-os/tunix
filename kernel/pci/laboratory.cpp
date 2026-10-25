#include <kernel/pci_laboratory.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>

extern "C" char kernel_phys_start[], kernel_phys_end[];

namespace kernel::pci {
namespace {
using namespace device;
constexpr uint16_t root_parent = UINT16_MAX;
constexpr size_t capacity = 2048;

struct Entry {
    ResourceNode node;
    ResourceToken token;
    Resource resource;
    uint16_t bridge;
};

ResourceRegistry registry;
Entry entries[capacity];
size_t used;

struct Exclusion {
    Space space;
    Range range;
};

Exclusion exclusions[512];
size_t excluded;

struct Acquisition {
    BarProbe probe;
    ResourceToken known_bar;
    bool hardware_published;
};

Acquisition acquisitions[8];
size_t probe_count;

bool claim(Space space, Range range, ClaimKind kind, uint64_t owner, uint16_t bridge,
           ResourceToken parent = {}) {
    if (used == capacity) {
        return false;
    }
    // Root/bridge windows authorize placement, not hardware access. Device
    // leaves additionally arbitrate against boot-long firmware reservations.
    if (kind == ClaimKind::exclusive && owner != 1 && space.kind != SpaceKind::bus &&
        !reserve_ownership(space, range, owner)) {
        return false;
    }
    auto& entry = entries[used];
    entry.resource = {space, range, owner, kind};
    const auto error = registry.claim(entry.node, entry.resource, parent, entry.token);
    if (error != ClaimError::none) {
        KLOG(error, "pci-resource", "conflict space=%u range=%x..%x owner=%u code=%u",
             uint64_t(space.kind), range.begin, range.end, owner, uint64_t(error));
        return false;
    }
    entry.bridge = bridge;
    ++used;
    return true;
}

bool enclosing(Space space, Range range, uint16_t bridge, ResourceToken& token) {
    bool found = false;
    for (size_t i = 0; i < used; ++i) {
        const auto& entry = entries[i];
        if (entry.bridge == bridge && entry.resource.kind == ClaimKind::window &&
            entry.resource.space == space && entry.resource.range.contains(range)) {
            if (found) {
                return false;
            }
            token = entry.token;
            found = true;
        }
    }
    return found;
}

bool exclude(Space space, Range range) {
    if (range.begin == range.end) {
        return true;
    }
    if (range.begin > range.end || excluded == 512) {
        return false;
    }
    // Merge exclusions before inserting any leaves, so overlapping boot/ACPI
    // descriptions preserve one kernel owner rather than conflict with itself.
    for (size_t i = 0; i < excluded;) {
        auto& other = exclusions[i];
        if (other.space == space && range.begin <= other.range.end &&
            other.range.begin <= range.end) {
            if (other.range.begin < range.begin) {
                range.begin = other.range.begin;
            }
            if (other.range.end > range.end) {
                range.end = other.range.end;
            }
            exclusions[i] = exclusions[--excluded];
            i = 0;
        } else {
            ++i;
        }
    }
    exclusions[excluded++] = {space, range};
    return true;
}

bool publish_exclusions() {
    const size_t windows = used;
    for (size_t x = 0; x < excluded; ++x) {
        const auto& blocked = exclusions[x];
        uint64_t cursor = blocked.range.begin;
        while (cursor < blocked.range.end) {
            uint64_t end = blocked.range.end;
            ResourceToken parent;
            for (size_t i = 0; i < windows; ++i) {
                const auto& entry = entries[i];
                if (entry.resource.kind != ClaimKind::window ||
                    entry.resource.space != blocked.space) {
                    continue;
                }
                const auto range = entry.resource.range;
                if (range.begin <= cursor && cursor < range.end) {
                    parent = entry.token;
                    if (range.end < end) {
                        end = range.end;
                    }
                } else if (cursor < range.begin && range.begin < end) {
                    end = range.begin;
                }
            }
            if (!claim(blocked.space, {cursor, end}, ClaimKind::exclusive, 1, root_parent,
                       parent)) {
                return false;
            }
            cursor = end;
        }
    }
    return true;
}

bool prepare(const acpi::Ecam& ecam) {
    const auto& roots = acpi::namespace_roots();
    if (roots.count != 1 || roots.roots[0].segment || roots.roots[0].first_bus ||
        roots.roots[0].last_bus != 255 || used) {
        return false;
    }
    const auto& root = roots.roots[0];
    for (size_t i = 0; i < root.window_count; ++i) {
        const auto& w = root.windows[i];
        Space space{static_cast<SpaceKind>(w.space), 0};
        if (w.producer) {
            if (!claim(space, w.range, ClaimKind::window, 1, root_parent)) {
                return false;
            }
        } else if (!exclude(space, w.range)) {
            return false;
        }
    }
    const Space memory{SpaceKind::memory, 0}, io{SpaceKind::io, 0};
    const auto& boot = memory::boot_information();
    if (!exclude(memory, {0, 0x100000}) || !exclude(io, {0, 0x1000}) ||
        !exclude(memory, {reinterpret_cast<uintptr_t>(kernel_phys_start),
                          reinterpret_cast<uintptr_t>(kernel_phys_end)})) {
        return false;
    }
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        const auto range = boot.region(i, type);
        // Explicit Q35 profile: low reserved firmware and the fixed top-of-4G
        // chipset region are blocked. Generic E820 reserved PCI holes are not
        // equivalent to firmware-owned bytes. Physical takeover stays disabled.
        if (type != 2 || range.end <= 0x80000000 || range.begin >= 0xfec00000) {
            if (!exclude(memory, {range.begin, range.end})) {
                return false;
            }
        }
    }
    const auto& fb = boot.framebuffer();
    if (fb.bytes && !exclude(memory, {fb.address, fb.address + fb.bytes})) {
        return false;
    }
    const auto& platform = acpi::platform();
    if (!exclude(memory, {platform.local_apic_address, platform.local_apic_address + 4096})) {
        return false;
    }
    for (size_t i = 0; i < platform.io_apic_count; ++i) {
        const auto address = platform.io_apics[i].address;
        if (!exclude(memory, {address, address + 4096})) {
            return false;
        }
    }
    for (size_t i = 0; i < platform.hpet_count; ++i) {
        const auto address = platform.hpets[i].registers.address;
        if (!exclude(memory, {address, address + 4096})) {
            return false;
        }
    }
    if (!publish_exclusions()) {
        return false;
    }
    const Range aperture{ecam.base + (uint64_t(ecam.first_bus) << 20),
                         ecam.base + ((uint64_t(ecam.last_bus) + 1) << 20)};
    return claim(memory, aperture, ClaimKind::exclusive, 1, root_parent);
}

bool read(ConfigWriter io, const Function& f, uint16_t offset, unsigned width, uint32_t& value) {
    return io.config.read(io.config.context, f.address, offset, width, value);
}

bool bridge_windows(ConfigWriter io, const Function& f, uint16_t index) {
    if (!f.secondary || f.secondary > f.subordinate) {
        return true; // Unconfigured bridge, no route or resource authority.
    }
    const auto add = [&](Space space, Range range) {
        ResourceToken parent;
        return enclosing(space, range, f.parent, parent) &&
               claim(space, range, ClaimKind::window, uint64_t(index) + 2, index, parent);
    };
    if (!add({SpaceKind::bus, f.address.segment}, {f.secondary, uint64_t(f.subordinate) + 1})) {
        return false;
    }
    uint32_t memory, prefetch, high_base, high_limit, ports, upper;
    if (!read(io, f, 0x20, 4, memory) || !read(io, f, 0x24, 4, prefetch) ||
        !read(io, f, 0x28, 4, high_base) || !read(io, f, 0x2c, 4, high_limit) ||
        !read(io, f, 0x1c, 2, ports) || !read(io, f, 0x30, 4, upper)) {
        return false;
    }
    if ((memory & 0x000f000f) || (prefetch & 15) > 1 ||
        (prefetch & 15) != ((prefetch >> 16) & 15) || (ports & 15) > 1 ||
        (ports & 15) != ((ports >> 8) & 15)) {
        return false;
    }
    uint64_t begin = uint64_t(memory & 0xfff0) << 16;
    uint64_t end = uint64_t(memory & 0xfff00000) + 0x100000;
    if (begin < end && !add({SpaceKind::memory, 0}, {begin, end})) {
        return false;
    }
    begin = uint64_t(prefetch & 0xfff0) << 16;
    uint64_t last = (prefetch & 0xfff00000) | 0xfffff;
    if (prefetch & 1) {
        begin |= uint64_t(high_base) << 32;
        last |= uint64_t(high_limit) << 32;
    }
    if (begin <= last && (last == UINT64_MAX || !add({SpaceKind::memory, 0}, {begin, last + 1}))) {
        return false;
    }
    begin = (ports & 0xf0) << 8;
    last = (ports & 0xf000) | 0xfff;
    if (ports & 1) {
        begin |= (upper & 0xffff) << 16;
        last |= upper & 0xffff0000;
    }
    return begin > last || (last < 65536 && add({SpaceKind::io, 0}, {begin, last + 1}));
}

bool quiesce_fixture(ConfigWriter io, const Function& f, uint64_t owner, Acquisition& acquisition) {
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
            !enclosing({SpaceKind::memory, 0}, registers, f.parent, parent) ||
            memory::boot_information().overlaps_module({registers.begin, registers.end}) ||
            !claim({SpaceKind::memory, 0}, registers, ClaimKind::exclusive, owner, root_parent,
                   parent)) {
            return false;
        }
        acquisition.known_bar = entries[used - 1].token;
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
    ResourceToken parent;
    const Space space{SpaceKind::memory, 0};
    const Range range{base, base + bytes};
    return enclosing(space, range, inventory.functions[index].parent, parent) &&
           claim(space, range, ClaimKind::exclusive, index + 2, root_parent, parent);
}

bool prepare_q35_resources(const acpi::Ecam& ecam) {
    return prepare(ecam);
}

bool acquire_q35_resources(ConfigWriter io, const Inventory& inventory, const acpi::Ecam& ecam) {
    if (!used || probe_count) {
        return false;
    }
    // Verify negative admission against the actual boot catalog, without writes
    // or inserting temporary nodes. Parent selection tests nested exclusions.
    const auto rejects = [](Space space, Range range, uint16_t bridge) {
        ResourceToken parent, output;
        enclosing(space, range, bridge, parent);
        ResourceNode scratch;
        return registry.claim(scratch, {space, range, 999, ClaimKind::exclusive}, parent, output) ==
               ClaimError::conflict;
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
        if ((f.header & 0x7f) == 1 && !bridge_windows(io, f, i)) {
            KLOG(error, "pci-resource", "bridge windows rejected index=%u", uint64_t(i));
            return false;
        }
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
        if (!quiesce_fixture(io, f, i + 2, acquisition)) {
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
                          registry.inspect(acquisition.known_bar, existing) &&
                          existing.space == space && existing.range.begin == bar.range.begin &&
                          existing.range.end == bar.range.end;
            } else {
                claimed =
                    (bar.io || (!boot.overlaps_module({bar.range.begin, bar.range.end}) &&
                                !boot.overlaps_framebuffer({bar.range.begin, bar.range.end}))) &&
                    enclosing(space, bar.range, f.parent, parent) &&
                    claim(space, bar.range, ClaimKind::exclusive, i + 2, root_parent, parent);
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
                    uint64_t(registry.count()), uint64_t(probe_count));
    return true;
}
}
