// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/iommu_scope.hpp>
#include <kernel/pci.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/clock.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/debug.hpp>

namespace kernel::device::intel_gop {
namespace {
bool inspect_ggtt(const Resources& resources, iommu::ReservedMemory reserved, uint64_t frame_offset,
                  uint64_t frame_bytes, GraphicsTranslationSnapshot& result) {
    const uint64_t table = resources.registers + Resources::table_offset;
    const auto table_bytes = resources.table_bytes;
    const auto map = memory::map_device({table}, table_bytes / 4096, memory::Access::read_only);
    if (!map.base)
        return false;

    struct Context {
        uintptr_t base;
        unsigned bytes;
        uint64_t deadline;
    } c{reinterpret_cast<uintptr_t>(map.base), table_bytes, clock::now() + 10000000000ull};

    const RegisterReader reader{
        &c, [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
            const auto& context = *static_cast<Context*>(opaque);
            if (width != 8 || (offset & 7) || offset >= context.bytes ||
                (!(offset & 4095) && clock::now() >= context.deadline))
                return false;
            value = *reinterpret_cast<volatile uint64_t*>(context.base + offset);
            return true;
        }};
    const bool valid = survey_adln_graphics_translations(
        reader, table_bytes, reserved.begin, reserved.end, frame_offset, frame_bytes, result);
    if (!memory::unmap_device(map))
        debug::panic("intel-gop", "graphics alias retirement failed");
    return valid;
}
}

// Both diagnosis and admission consume the requester-specific BAR geometry,
// framebuffer and independently established firmware reservations.
static bool verify_scanout(const pci::Inventory& inventory, size_t index, const Resources& r,
                           iommu::ReservedMemory reserved, GraphicsTranslationSnapshot& result) {
    const auto& frame = memory::boot_information().framebuffer();
    return frame.type == 1 &&
           pci::firmware_display_in_bar(inventory, index, 2, r.aperture_bytes, frame.address,
                                        frame.bytes) &&
           pci::exclusive_bar_start(inventory, index, 0, r.registers, r.register_bytes) &&
           inspect_ggtt(r, reserved, frame.address - r.aperture, frame.bytes, result);
}

bool discover_resources(pci::Config config, const pci::Function& f, GraphicsSnapshot& gpu,
                        Resources& resources) {
    Resources r;
    if (!survey_adln_graphics(ConfigReader{config, f.address}.reader(), gpu) ||
        gpu.command != f.command || !decode_resources(gpu, r))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        if (gpu.bars[i] != f.bars[i])
            return false;

    uint32_t io, unused;
    if (!config.read(config.context, f.address, 0x20, 4, io) || io != f.bars[4] ||
        !config.read(config.context, f.address, 0x24, 4, unused) || unused || f.bars[5])
        return false;
    if ((io & ~3u) || (gpu.command & 1)) {
        if ((io & (Resources::legacy_io_bytes - 1)) != 1 || io < Resources::legacy_io_bytes ||
            io > UINT16_MAX)
            return false;
        r.legacy_io = io & ~3u;
    } else if (io != 0 && io != 1)
        return false;
    resources = r;
    return true;
}

bool qualify_graphics(pci::Config config, const pci::Inventory& inventory, size_t index,
                      const Resources& claimed, const iommu::ReservedMemory* ranges, size_t count) {
    if (index >= inventory.count)
        return false;
    const auto& f = inventory.functions[index];
    iommu::ReservedMemory reserved{};
    if (!supports_preservation(f, count, f.command) || !reserved_span(ranges, count, reserved))
        return false;
    const auto* companion = companion_host(inventory, f);
    if (!companion)
        return false;

    iommu::Scope scope{};
    OwnedArray<iommu::ReservedMemory> observed;
    size_t n = 0;
    if (!observed.allocate(count) ||
        iommu::inspect_intel_route(acpi::platform().io, inventory, config, index, scope,
                                   observed.data, count, n) != iommu::ScopeError::none ||
        n != count)
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (ranges[i].begin != observed[i].begin || ranges[i].end != observed[i].end ||
            !memory::boot_information().reserved_dma_memory({ranges[i].begin, ranges[i].end}))
            return false;
    }
    GraphicsSnapshot gpu{};
    GraphicsHostSnapshot host{};
    Resources live;
    if (!discover_resources(config, f, gpu, live) || !(live == claimed) ||
        !survey_adln_graphics_host(ConfigReader{config, companion->address}.reader(), host) ||
        !adln_graphics_reserved_layout(gpu, host, reserved.begin, reserved.end))
        return false;
    for (size_t i = 0; i < count; ++i)
        if (!device::reserve_ownership({device::SpaceKind::memory, 0},
                                       {ranges[i].begin, ranges[i].end}, 0))
            return false;

    GraphicsTranslationSnapshot result;
    const bool valid = verify_scanout(inventory, index, live, reserved, result);
    KLOG(info, "intel-gop",
         "GGTT=%x bytes=%u RMRRs=%u present=%u outside=%u unsupported=%u missing=%u",
         live.registers + Resources::table_offset, uint64_t(live.table_bytes), uint64_t(count),
         result.present, result.outside, result.unsupported, result.framebuffer_missing);
    return valid && result.present && !result.outside && !result.unsupported &&
           !result.framebuffer_missing;
}

#if TUNIX_DIAGNOSTIC_BOOT
void report_configuration(const pci::Inventory& inventory, size_t index, pci::Config config,
                          const iommu::ReservedMemory* reservations, size_t count) {
    const auto& function = inventory.functions[index];
    GraphicsSnapshot graphics{};
    bool graphics_valid = false;
    if (matches_gpu(function) || matches_host(function)) {
        ConfigReader cfg{config, function.address};
        const auto reader = cfg.reader();
        GraphicsHostSnapshot host;
        if (matches_host(function)) {
            if (survey_adln_graphics_host(reader, host)) {
                KLOG(info, "iommu-survey", "graphics host GGC=%x BDSM=%x BGSM=%x",
                     uint64_t(host.control), uint64_t(host.data), uint64_t(host.gtt));
                KLOG(info, "iommu-survey", "graphics host TSEGMB=%x TOLUD=%x (raw evidence)",
                     uint64_t(host.tseg), uint64_t(host.low_top));
            } else {
                KLOG(warning, "iommu-survey",
                     "graphics host configuration unavailable or unstable");
            }
        } else if (survey_adln_graphics(reader, graphics)) {
            graphics_valid = true;
            KLOG(info, "iommu-survey", "graphics command=%x GGC=%x BDSM=%x:%x",
                 uint64_t(graphics.command), uint64_t(graphics.control),
                 uint64_t(graphics.base_high), uint64_t(graphics.base_low));
            KLOG(info, "iommu-survey", "graphics BAR0=%x:%x BAR2=%x:%x (no sizing)",
                 uint64_t(graphics.bars[1]), uint64_t(graphics.bars[0]), uint64_t(graphics.bars[3]),
                 uint64_t(graphics.bars[2]));
            KLOG(info, "iommu-survey", "graphics DSM=[%x,%x) reserved-map=%u (no authority)",
                 graphics.data_begin, graphics.data_end,
                 uint64_t(memory::boot_information().reserved_dma_memory(
                     {graphics.data_begin, graphics.data_end})));
        } else {
            KLOG(warning, "iommu-survey", "graphics configuration absent, unsupported or unstable");
        }
    }
    if (!graphics_valid || !count)
        return;
    const auto* host = companion_host(inventory, function);
    GraphicsHostSnapshot snapshot{};
    if (!host || !survey_adln_graphics_host(ConfigReader{config, host->address}.reader(), snapshot))
        return;
    iommu::ReservedMemory span{};
    Resources r;
    if (!reserved_span(reservations, count, span) ||
        !adln_graphics_reserved_layout(graphics, snapshot, span.begin, span.end) ||
        !(graphics.command & 2) || !decode_resources(graphics, r))
        return;
    for (unsigned b = 0; b < 4; ++b)
        if (graphics.bars[b] != function.bars[b])
            return;
    for (size_t i = 0; i < count; ++i)
        if (!memory::boot_information().reserved_dma_memory(
                {reservations[i].begin, reservations[i].end}))
            return;
    const auto& boot = memory::boot_information();
    if (boot.overlaps_framebuffer({r.registers, r.registers + r.register_bytes}) ||
        !device::reserve_ownership({device::SpaceKind::memory, 0},
                                   {r.registers, r.registers + r.register_bytes}, 0))
        return;
    GraphicsTranslationSnapshot result;
    if (verify_scanout(inventory, index, r, span, result))
        KLOG(info, "iommu-survey",
             "graphics GGTT present=%u outside=%u unsupported=%u framebuffer-missing=%u",
             result.present, result.outside, result.unsupported, result.framebuffer_missing);
    else
        KLOG(warning, "iommu-survey", "graphics GGTT incomplete/unstable; no preservation proof");
}
#endif
}
