#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/iommu_scope.hpp>
#include <kernel/pci.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

namespace kernel::device::intel_gop {
namespace {
// Alder Lake-N divides the graphics register BAR into registers and a GGTT.
constexpr uint64_t table_bytes = bar_bytes[0] / 2;
bool inspect_ggtt(uint64_t table, iommu::ReservedMemory reserved, uint64_t frame_offset,
                  uint64_t frame_bytes, GraphicsTranslationSnapshot& result) {
    const auto map = memory::map_device({table}, table_bytes / 4096,
                                        memory::Access::read_only);
    if (!map.base)
        return false;

    struct Context {
        uintptr_t base;
        uint64_t deadline;
    } c{reinterpret_cast<uintptr_t>(map.base), clock::now() + 10000000000ull};

    const RegisterReader reader{&c, [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
        const auto& context = *static_cast<Context*>(opaque);
        if (width != 8 || (offset & 7) || offset >= table_bytes ||
            (!(offset & 4095) && clock::now() >= context.deadline))
            return false;
        value = *reinterpret_cast<volatile uint64_t*>(context.base + offset);
        return true;
    }};
    const bool valid =
        survey_adln_graphics_translations(reader, table_bytes, reserved.begin, reserved.end,
                                          frame_offset, frame_bytes, result);
    if (!memory::unmap_device(map))
        debug::panic("intel-gop", "graphics alias retirement failed");
    return valid;
}
}

bool qualify_graphics(pci::Config config, const pci::Inventory& inventory, size_t index,
                      const iommu::ReservedMemory* ranges, size_t range_count) {
    if (index >= inventory.count || !ranges) return false;
    const auto& function = inventory.functions[index];
    if (!supports_preservation(function, range_count, function.command)) return false;
    const auto reserved = ranges[0];
    const auto* companion = companion_host(inventory, function);
    if (!companion) return false;
    // Re-read the live route before borrowing the GGTT. The plan's retained
    // snapshot alone cannot establish that the same requester is still covered.
    iommu::Scope scope{};
    iommu::ReservedMemory observed{};
    size_t count = 0;
    if (iommu::inspect_intel_route(acpi::platform().io, inventory, config, index, scope,
                                   &observed, 1, count) != iommu::ScopeError::none ||
        count != 1 || observed.begin != reserved.begin || observed.end != reserved.end)
        return false;
    ConfigReader g{config, function.address}, h{config, companion->address};
    GraphicsSnapshot gpu{};
    GraphicsHostSnapshot host{};
    if (!survey_adln_graphics(g.reader(), gpu) || !survey_adln_graphics_host(h.reader(), host) ||
        !adln_graphics_reserved_layout(gpu, host, reserved.begin, reserved.end))
        return false;
    const auto& boot = memory::boot_information();
    if (!boot.reserved_dma_memory({reserved.begin, reserved.end}) ||
        !device::reserve_ownership({device::SpaceKind::memory, 0}, {reserved.begin, reserved.end},
                                   0) ||
        ((gpu.control >> 6) & 3) != 3 || (gpu.command & 7) != 7 || (gpu.bars[0] & 15) != 4 ||
        (gpu.bars[2] & 15) != 12)
        return false;
    const uint64_t registers = (uint64_t(gpu.bars[1]) << 32) | (gpu.bars[0] & ~15u);
    const uint64_t aperture = (uint64_t(gpu.bars[3]) << 32) | (gpu.bars[2] & ~15u);
    const auto& frame = boot.framebuffer();
    if (!registers || registers > UINT64_MAX - 2 * table_bytes || !frame.bytes ||
        frame.address < aperture || frame.address - aperture >= bar_bytes[2] ||
        frame.bytes > bar_bytes[2] - (frame.address - aperture))
        return false;
    GraphicsTranslationSnapshot result;
    const bool valid = inspect_ggtt(registers + table_bytes, reserved, frame.address - aperture,
                                    frame.bytes, result);
    KLOG(info, "intel-gop", "graphics present=%u outside=%u unsupported=%u missing=%u",
         result.present, result.outside, result.unsupported, result.framebuffer_missing);
    return valid && result.present && !result.outside && !result.unsupported &&
           !result.framebuffer_missing;
}

#if TUNIX_DIAGNOSTIC_BOOT
// Qualified Alder Lake-N graphics register layout. Retain firmware ownership; borrow an RO/UC alias
// of the GGTT window, never the adjacent command/engine register block.
static void report_graphics_translations(const GraphicsSnapshot& gpu, const GraphicsHostSnapshot& host,
                                  iommu::ReservedMemory reservation) {
    const auto& boot = memory::boot_information();
    if (!adln_graphics_reserved_layout(gpu, host, reservation.begin, reservation.end) ||
        !boot.reserved_dma_memory({reservation.begin, reservation.end}) ||
        ((gpu.control >> 6) & 3) != 3 || !(gpu.command & 2) || (gpu.bars[0] & 15) != 4 ||
        (gpu.bars[2] & 15) != 12) {
        KLOG(warning, "iommu-survey",
             "graphics GGTT skipped: layout/ownership prerequisites absent");
        return;
    }
    const uint64_t registers = (uint64_t(gpu.bars[1]) << 32) | (gpu.bars[0] & ~15u);
    const uint64_t aperture = (uint64_t(gpu.bars[3]) << 32) | (gpu.bars[2] & ~15u);
    constexpr uint64_t register_bytes = bar_bytes[0];
    const auto& frame = boot.framebuffer();
    if (!registers || (registers & (register_bytes - 1)) ||
        registers > UINT64_MAX - register_bytes || !aperture || !frame.bytes ||
        frame.address < aperture || frame.address - aperture > UINT64_MAX - frame.bytes ||
        boot.overlaps_framebuffer({registers, registers + register_bytes}))
        return;
    const auto table = registers + table_bytes;
    if (!device::reserve_ownership({device::SpaceKind::memory, 0},
                                   {registers, registers + register_bytes}, 0))
        return;
    KLOG(info, "iommu-survey", "graphics layout agrees; surveying GGTT read-only (10s bound)");
    GraphicsTranslationSnapshot result;
    const bool valid = inspect_ggtt(table, reservation, frame.address - aperture, frame.bytes, result);
    if (!valid) {
        KLOG(warning, "iommu-survey", "graphics GGTT incomplete/unstable; no preservation proof");
        return;
    }
    KLOG(info, "iommu-survey",
         "graphics GGTT present=%u outside=%u unsupported=%u framebuffer-missing=%u",
         result.present, result.outside, result.unsupported, result.framebuffer_missing);
    if (result.outside)
        KLOG(warning, "iommu-survey", "graphics GGTT first outside index=%x entry=%x",
             result.first_outside_index, result.first_outside_entry);
    KLOG(info, "iommu-survey", "graphics GGTT observation grants no ownership or DMA authority");
}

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
                 uint64_t(graphics.bars[1]), uint64_t(graphics.bars[0]),
                 uint64_t(graphics.bars[3]), uint64_t(graphics.bars[2]));
            KLOG(info, "iommu-survey", "graphics DSM=[%x,%x) reserved-map=%u (no authority)",
                 graphics.data_begin, graphics.data_end,
                 uint64_t(memory::boot_information().reserved_dma_memory(
                     {graphics.data_begin, graphics.data_end})));
        } else {
            KLOG(warning, "iommu-survey",
                 "graphics configuration absent, unsupported or unstable");
        }
    }
    if (!graphics_valid || !count) return;
    const auto* host = companion_host(inventory, function);
    GraphicsHostSnapshot snapshot{};
    if (!host || !survey_adln_graphics_host(ConfigReader{config, host->address}.reader(), snapshot))
        return;
    for (size_t i = 0; i < count; ++i)
        if (adln_graphics_reserved_layout(graphics, snapshot, reservations[i].begin, reservations[i].end))
            report_graphics_translations(graphics, snapshot, reservations[i]);
}
#endif
}
