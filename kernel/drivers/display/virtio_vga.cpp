// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/virtio_vga.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <kernel/virtio_pci.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::display::virtio_vga {
using namespace pci;
using namespace device;

bool requested(const Function& f) {
    if (!matches(device::gpu::virtio_policy, f))
        return false;
    memory::ByteView setting;
    return memory::boot_information().argument("virtio_gpu", setting) && setting.size == 1 &&
           setting.data[0] == '1';
}

// The Q35 software VGA model has separate register and MSI-X BARs. Do not
// size-probe BAR0 or disable memory decoding while the GOP console is live.
// The driver receives the register grant independently of the VGA aperture claim.
bool acquire(ConfigWriter io, const Inventory& inventory, size_t index, AcquisitionClaims claims,
             DeviceAcquisition& out) {
    const auto& f = inventory.functions[index];
    const auto read = [&](unsigned offset, unsigned width, uint32_t& value) {
        return io.config.read(io.config.context, f.address, offset, width, value);
    };
    const auto& fb = memory::boot_information().framebuffer();
    const auto* provider = reviewed_provider(f);
    uint64_t registers;
    if (!provider || !provider->register_address(f, registers) || (f.bars[0] & 15) != 8 ||
        !exclusive_bar_start(inventory, index, provider->register_bar, registers,
                             provider->register_bytes))
        return false;
    uint8_t snapshot[256];
    for (unsigned i = 0; i < sizeof(snapshot); i += 4) {
        uint32_t word;
        if (!read(i, 4, word))
            return false;
        for (unsigned j = 0; j < 4; ++j)
            snapshot[i + j] = uint8_t(word >> (8 * j));
    }
    virtio::Bar bars[6]{};
    // A sizing write would turn off GOP decoding. First bound capability
    // decoding by each assigned BAR's maximum possible alignment. This pass
    // grants no access. Below we claim only the extents proved by the live
    // capabilities and the runtime reparses against the retained claims.
    for (unsigned i = 1; i < 6; ++i) {
        uint64_t base;
        if (assigned_memory_bar(f, i, base))
            bars[i] = {base & -base, true, base};
    }
    bars[provider->register_bar] = {provider->register_bytes, true, registers};
    virtio::Layout layout;
    if (!virtio::parse(snapshot, bars, layout, virtio::Function::gpu) ||
        !virtio::reviewed_gpu_layout(layout) || f.capabilities[msix] != layout.msix_capability ||
        (virtio::little(snapshot + layout.msix_capability + 2, 2) & 0x8000) ||
        f.ambiguous_capabilities ||
        !verify_catalog_path(platform_catalog(), inventory, io.config, platform_catalog().epoch,
                             index + 1))
        return false;
    // virtio-vga implements the Bochs read-only VIDEO_MEMORY_64K register
    // in its standard VGA MMIO window. GRUB may place GOP inside that BAR.
    if (!(virtio::little(snapshot + 4, 2) & 2))
        return false; // PCI memory decode must be live.
    auto vga = memory::map_device({registers}, 1, memory::Access::read_only);
    if (!vga.base)
        return false;
    const auto* vbe = reinterpret_cast<const volatile uint16_t*>(uintptr_t(vga.base) + 0x500);
    const uint64_t aperture_bytes = uint64_t(vbe[0x0a]) << 16;
    uint64_t aperture;
    if (!memory::unmap_device(vga) || !aperture_bytes || (aperture_bytes & (aperture_bytes - 1)) ||
        !assigned_memory_bar(f, 0, aperture) ||
        !exclusive_bar_start(inventory, index, 0, aperture, aperture_bytes))
        return false;
    out.firmware_display =
        firmware_display_in_bar(inventory, index, 0, aperture_bytes, fb.address, fb.bytes);
    if (!out.firmware_display &&
        (!fb.bytes || fb.type != 1 || fb.address > UINT64_MAX - fb.bytes ||
         (fb.address < aperture + aperture_bytes && aperture < fb.address + fb.bytes)))
        return false; // Ambiguous legacy VGA routing or a partially overlapping GOP surface.
    out.epoch = platform_catalog().epoch;
    out.record = index + 1;
    out.owner = index + 2;
    out.state = AcquisitionState::retained;
    out.extents[0] = {{registers, registers + provider->register_bytes},
                      provider->register_bar,
                      false,
                      true,
                      true};
    out.count = 1;
    for (unsigned i = 1; i < 6; ++i) {
        const auto base = bars[i].base;
        if (!base || i == provider->register_bar)
            continue;
        uint64_t end = 0;
        if (i == layout.msix_table.bar)
            end = uint64_t(layout.msix_table.offset) + layout.msix_table.bytes;
        if (i == layout.msix_pending.bar) {
            const auto pba = uint64_t(layout.msix_pending.offset) + layout.msix_pending.bytes;
            if (end < pba)
                end = pba;
        }
        if (i == layout.host_bar)
            end = layout.host_base - base + layout.host_bytes;
        if (!end || end > bars[i].bytes)
            return false;
        uint64_t extent = memory::page_size;
        while (extent < end)
            extent <<= 1;
        if (!exclusive_bar_start(inventory, index, i, base, extent))
            return false;
        out.extents[out.count++] = {
            {base, base + extent}, uint8_t(i), false, bool(f.bars[i] & 4), bool(f.bars[i] & 8)};
    }
    // The active GOP already reserves its pixels. A secondary GPU has no
    // firmware-console claim, so reserve its complete independently proven BAR.
    if (!out.firmware_display)
        out.extents[out.count++] = {{aperture, aperture + aperture_bytes}, 0, false, false, true};
    if (!claims.configuration(claims.context, index, out.owner))
        return false;
    for (size_t i = 0; i < out.count; ++i)
        if (!claims.resource(claims.context, index, out.extents[i], out.owner, out.claims[i]))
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
    if (!read(4, 2, command) || !(command & 2) ||
        ((command & 4) && !io.write(io.config.context, f.address, 4, 2, command & ~4u)) ||
        !read(4, 2, observed) || observed != (command & ~4u))
        return false;
    out.state = AcquisitionState::acquired;
    return true;
}
}
