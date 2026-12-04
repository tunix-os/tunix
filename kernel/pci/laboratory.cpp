#include <kernel/pci_laboratory.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <kernel/virtio_pci.hpp>
#include <kernel/pci_acquisition.hpp>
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
constexpr size_t root_parent = SIZE_MAX;

struct Acquisition {
    DeviceAcquisition device;
    BarProbe probe;
    ResourceToken known_bar;
    bool hardware_published;
};

OwnedArray<Acquisition> acquisitions;
size_t probe_count;

bool read(ConfigWriter io, const Function& f, uint16_t offset, unsigned width, uint32_t& value) {
    return io.config.read(io.config.context, f.address, offset, width, value);
}

bool configuration_claim(void*, size_t index, uint64_t owner) {
    const auto a = platform_inventory().functions[index].address;
    const uint64_t requester = (uint64_t(a.bus) << 8) | (a.device << 3) | a.function;
    return reserve_ownership({SpaceKind::configuration, a.segment}, {requester, requester + 1},
                             owner);
}

bool resource_claim(void*, size_t index, const Bar& bar, uint64_t owner, ResourceToken& token) {
    return reserve_platform_resource(index, bar.io ? SpaceKind::io : SpaceKind::memory, bar.range,
                                     owner, token);
}

bool describe_edu(void*, const Function& f, Bar* bars, size_t& count) {
    if (f.vendor != 0x1234 || f.device_id != 0x11e8)
        return false;
    // QEMU EDU v1: complete documented extent, independent of chipset/root placement.
    const uint64_t base = f.bars[0] & ~15u;
    bars[0] = {{base, base + (1u << 20)}, 0, false, false, false};
    count = 1;
    return true;
}

bool quiesce_edu(void*, ConfigWriter io, const Function& f) {
    uint32_t command;
    if (!read(io, f, 4, 2, command) || !(command & 2))
        return false;
    auto mapping = memory::map_device({f.bars[0] & ~15ull}, 1);
    if (!mapping.base)
        return false;
    auto* words = static_cast<volatile uint32_t*>(mapping.base);
    const bool idle = words[0] == 0x010000ed && words[0x20 / 4] == 0 && words[0x24 / 4] == 0 &&
                      words[0x98 / 4] == 0;
    if (!memory::unmap_device(mapping))
        debug::panic("pci-resource", "EDU register mapping retirement failed");
    uint32_t control = 0;
    const auto msi = f.capabilities[Capability::msi];
    return idle && msi && read(io, f, msi + 2, 2, control) && !(control & 1);
}

bool describe_nic(void*, const Function& f, Bar* bars, size_t& count) {
    if (!(TUNIX_IOMMU_BOOT || TUNIX_NIC_LAB) || !device::nic::reviewed(f)) {
        return false;
    }
    if (device::matches(device::nic::virtio_policy, f)) {
        // Modern-only QEMU layout: MSI-X BAR1 and 64-bit prefetchable BAR4/5.
        // Size probing below must agree with these complete acquired extents.
        if (f.bars[0] || f.bars[2] || f.bars[3] || !f.bars[1] ||
            (f.bars[1] & 15) || (f.bars[4] & 15) != 12)
            return false;
        const auto base = (uint64_t(f.bars[5]) << 32) | (f.bars[4] & ~15ull);
        if (!base || base > UINT64_MAX - 16384) return false;
        bars[0] = {{f.bars[1], uint64_t(f.bars[1]) + 4096}, 1, false, false, false};
        bars[1] = {{base, base + 16384}, 4, false, true, true};
        count = 2;
        return true;
    }
    // Complete e1000e model extents, not a physical-firmware handoff claim.
    constexpr uint64_t sizes[]{128 * 1024, 128 * 1024, 32, 16 * 1024};
    for (unsigned i = 0; i < 4; ++i) {
        const bool port = i == 2;
        const auto base = uint64_t(f.bars[i] & (port ? ~3u : ~15u));
        if (!base || bool(f.bars[i] & 1) != port || (!port && (f.bars[i] & 15))) {
            return false;
        }
        bars[i] = {{base, base + sizes[i]}, uint8_t(i), port, false, false};
    }
    if (f.bars[4] || f.bars[5]) {
        return false;
    }
    count = 4;
    return true;
}

bool quiesce_nic(void*, ConfigWriter io, const Function& f) {
    const auto* provider = device::reviewed_provider(f);
    uint32_t command, msi_control, msix_control;
    if (!provider || !read(io, f, 4, 2, command) || !(command & 2) || (!provider->message_msix && !f.capabilities[msi]) ||
        !f.capabilities[msix] || (f.capabilities[msi] &&
        (!read(io, f, f.capabilities[msi] + 2, 2, msi_control) || (msi_control & 1))) || !read(io, f, f.capabilities[msix] + 2, 2, msix_control) ||
        (msix_control & 0x8000)) {
        return false;
    }
    if (provider->message_msix) {
        // Validate capability offsets before even issuing the reset write.
        uint8_t snapshot[256];
        for (unsigned i = 0; i < sizeof(snapshot); i += 4) {
            uint32_t word;
            if (!read(io, f, i, 4, word)) return false;
            for (unsigned j = 0; j < 4; ++j) snapshot[i + j] = uint8_t(word >> (8 * j));
        }
        device::virtio::Bar bars[6]{};
        bars[1] = {4096, true}; bars[4] = {16384, true};
        device::virtio::Layout layout;
        if (!device::virtio::parse(snapshot, bars, layout) ||
            !device::virtio::reviewed_net_layout(layout)) return false;
    }
    uint64_t physical;
    if (!provider->register_address(f, physical)) return false;
    auto mapping = memory::map_device({physical}, provider->kernel_pages);
    if (!mapping.base) {
        return false;
    }
    const bool okay = provider->sanitize(static_cast<volatile uint32_t*>(mapping.base), 0, {});
    if (!memory::unmap_device(mapping)) {
        debug::panic("pci-resource", "NIC register mapping retirement failed");
    }
    return okay;
}

// The Q35 software VGA model has separate register and MSI-X BARs. Do not
// size-probe BAR0 or disable memory decoding while the GOP console is live.
// Retain only the two complete register extents for the driver grant.
bool acquire_gpu(ConfigWriter io, const Inventory& inventory, size_t index, DeviceAcquisition& out) {
    const auto& f = inventory.functions[index];
    const auto& fb = memory::boot_information().framebuffer();
    const auto* provider = reviewed_provider(f);
    uint64_t registers, table, vga;
    if (!provider || !provider->register_address(f, registers) ||
        !assigned_memory_bar(f, 4, table) || !assigned_memory_bar(f, 0, vga) ||
        f.bars[1] || f.bars[5] || (f.bars[4] & 15) || vga != fb.address ||
        !firmware_display_aperture(inventory, index, vga, fb.bytes) ||
        !exclusive_bar_start(inventory, index, 2, registers, provider->register_bytes) ||
        !exclusive_bar_start(inventory, index, 4, table, 4096))
        return false;
    uint8_t snapshot[256];
    for (unsigned i = 0; i < sizeof(snapshot); i += 4) {
        uint32_t word;
        if (!read(io, f, i, 4, word))
            return false;
        for (unsigned j = 0; j < 4; ++j)
            snapshot[i+j] = uint8_t(word >> (8*j));
    }
    virtio::Bar bars[6]{};
    bars[2] = {provider->register_bytes, true};
    bars[4] = {4096, true};
    virtio::Layout layout;
    if (!virtio::parse(snapshot, bars, layout, virtio::Function::gpu) ||
        !virtio::reviewed_gpu_layout(layout) || f.capabilities[msix] != layout.msix_capability ||
        (virtio::little(snapshot + layout.msix_capability + 2, 2) & 0x8000) ||
        f.ambiguous_capabilities || !verify_catalog_path(platform_catalog(), inventory, io.config,
                                                          platform_catalog().epoch, index + 1))
        return false;
    out.epoch = platform_catalog().epoch;
    out.record = index + 1;
    out.owner = index + 2;
    out.state = AcquisitionState::retained;
    out.extents[0] = {{registers, registers + provider->register_bytes}, 2, false, true, true};
    out.extents[1] = {{table, table + 4096}, 4, false, false, false};
    out.count = 2;
    if (!configuration_claim(nullptr, index, out.owner))
        return false;
    for (size_t i = 0; i < out.count; ++i)
        if (!resource_claim(nullptr, index, out.extents[i], out.owner, out.claims[i]))
            return false;
    auto map = memory::map_device({registers}, provider->kernel_pages);
    if (!map.base)
        return false;
    // Firmware must be using VGA scanout. An active virtio resource would
    // disappear on reset and requires a different seamless handoff.
    const bool idle = provider->quiescent(static_cast<volatile uint32_t*>(map.base));
    if (!memory::unmap_device(map) || !idle)
        return false;
    uint32_t command, observed;
    if (!read(io, f, 4, 2, command) || !(command & 2) ||
        ((command & 4) && !io.write(io.config.context, f.address, 4, 2, command & ~4u)) ||
        !read(io, f, 4, 2, observed) || observed != (command & ~4u))
        return false;
    out.state = AcquisitionState::acquired;
    return true;
}

bool acquire_fixture(ConfigWriter io, const Function& f, size_t index, Acquisition& acquisition) {
    if (f.vendor == 0x1234 ||
        ((TUNIX_IOMMU_BOOT || TUNIX_NIC_LAB) && device::nic::reviewed(f))) {
        const AcquisitionProvider provider =
            f.vendor == 0x1234 ? AcquisitionProvider{nullptr, describe_edu, quiesce_edu}
                               : AcquisitionProvider{nullptr, describe_nic, quiesce_nic};
        if (!acquire_device(platform_catalog(), platform_inventory(), platform_catalog().epoch,
                            index + 1, index + 2, io, provider,
                            {nullptr, configuration_claim, resource_claim}, acquisition.device)) {
            KLOG(error, "pci-resource",
                 "provider rejected state=%u published=%u extents=%u probe=%u diagnostic=%u",
                 uint64_t(acquisition.device.state),
                 uint64_t(acquisition.device.hardware_published),
                 uint64_t(acquisition.device.count), uint64_t(acquisition.device.probe.count),
                 uint64_t(f.diagnostic_only));
            return false;
        }
        console::printf("pci: provider acquired epoch=%u record=%u BME=off grants=0\n",
                        acquisition.device.epoch, acquisition.device.record);
        acquisition.known_bar = acquisition.device.claims[0];
        acquisition.probe = acquisition.device.probe;
        acquisition.hardware_published = acquisition.device.hardware_published;
        return true;
    }
    // Variable-size pci-testdev is a destructive-probe test only. This exception
    // is outside acquire_device(), and forbidden with live firmware. It has no
    // DMA engine/IRQ source. Physical providers must supply complete extents.
    if (TUNIX_ACPI_HARDWARE || f.vendor != 0x1b36 || f.device_id != 5 ||
        !configuration_claim(nullptr, index, index + 2))
        return false;
    uint32_t command;
    if (!read(io, f, 4, 2, command))
        return false;
    acquisition.hardware_published = true;
    if ((command & 4) && !io.write(io.config.context, f.address, 4, 2, command & ~4u))
        return false;
    return probe_quiescent(io, f.address, acquisition.probe) == ProbeError::none;
}

}

bool gpu_handoff_requested(const Function& f) {
    if (!matches(device::gpu::virtio_policy, f))
        return false;
    memory::ByteView setting;
    return memory::boot_information().argument("virtio_gpu", setting) &&
           setting.size == 1 && setting.data[0] == '1';
}

const DeviceAcquisition* fixture_acquisition(uint64_t epoch, uint64_t record) {
    for (size_t i = 0; i < probe_count; ++i) {
        const auto& acquired = acquisitions[i].device;
        if (acquired.state == AcquisitionState::acquired && acquired.epoch == epoch &&
            acquired.record == record) {
            return &acquired;
        }
    }
    return nullptr;
}

bool acquire_fixture_resources(ConfigWriter io, const Inventory& inventory, const acpi::Ecam& ecam,
                               bool laboratory) {
    if (!platform_resources().ready() || probe_count) {
        return false;
    }
    // Verify negative admission against the actual boot catalog, without writes
    // or inserting temporary nodes. Parent selection tests nested exclusions.
    const auto rejects = [](Space space, Range range, size_t bridge) {
        return platform_resources().conflicts(space, range, bridge);
    };
    const auto& framebuffer = memory::boot_information().framebuffer();
    const uint64_t display = framebuffer.bytes ? framebuffer.address : 0xb8000;
    if (laboratory &&
        (!rejects({SpaceKind::memory, 0}, {0x200000, 0x201000}, root_parent) ||
         !rejects({SpaceKind::memory, 0}, {ecam.base, ecam.base + 4096}, root_parent) ||
         !rejects({SpaceKind::memory, 0}, {display, display + 1}, root_parent))) {
        return false;
    }
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (gpu_handoff_requested(f)) {
            if (!acquisitions.ensure(probe_count + 1) ||
                !acquire_gpu(io, inventory, i, acquisitions[probe_count++].device))
                return false;
            continue;
        }
        // Only explicitly reviewed emulator handoff providers may quiesce/probe.
        // All other devices remain firmware/kernel-owned and read-only.
        if ((!laboratory && !device::nic::reviewed(f)) ||
            !((f.vendor == 0x1234 && f.device_id == 0x11e8) ||
              (f.vendor == 0x1b36 && f.device_id == 5) ||
              ((TUNIX_IOMMU_BOOT || TUNIX_NIC_LAB) && device::nic::reviewed(f)))) {
            continue;
        }
        if (!acquisitions.ensure(probe_count + 1)) {
            return false;
        }
        auto& acquisition = acquisitions[probe_count++];
        auto& probe = acquisition.probe;
        if (!acquire_fixture(io, f, i, acquisition)) {
            KLOG(error, "pci-resource", "fixture quiescence not established; ownership retained");
            return false;
        }
        for (size_t b = 0; b < probe.count; ++b) {
            const auto& bar = probe.bars[b];
            ResourceToken parent;
            Space space{bar.io ? SpaceKind::io : SpaceKind::memory, 0};
            const auto& boot = memory::boot_information();
            bool claimed = false;
            if (acquisition.known_bar.node) {
                Resource existing;
                claimed = b < acquisition.device.count &&
                          platform_resources().inspect(acquisition.device.claims[b], existing) &&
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
        if (probe.disabled && !restore_decoding(io, probe)) {
            return false;
        }
    }
    if (!probe_count && laboratory) {
        return false;
    }
    if (laboratory) {
        console::write("pci: fixture quiescence verified; no DMA or IRQ activation\n");
        console::write("pci: resource conflicts RAM/ECAM/display/BAR rejected\n");
        console::printf(
            "pci: fixture resources claimed=%u devices=%u BAR save/restore verified BME=off\n",
            uint64_t(platform_resources().count()), uint64_t(probe_count));
    } else {
        KLOG(info, "pci", "reviewed boot resources acquired=%u; DMA remains disabled",
             uint64_t(probe_count));
    }
    return true;
}
}
