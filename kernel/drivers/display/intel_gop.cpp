#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/iommu_scope.hpp>
#include <kernel/pci.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

namespace kernel::device::intel_gop {
bool qualify_graphics(pci::Config config, const pci::Inventory& inventory, GraphicsSnapshot& gpu,
                      GraphicsHostSnapshot& host, iommu::ReservedMemory& reserved) {
    size_t gpu_index = SIZE_MAX;
    size_t host_index = SIZE_MAX;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (!matches_gpu(f) && !matches_host(f))
            continue;

        struct ConfigContext {
            pci::Config config;
            pci::Address address;
        } c{config, f.address};

        const RegisterReader reader{&c, [](void* opaque, unsigned o, unsigned w, uint64_t& v) {
                                        auto& c = *static_cast<ConfigContext*>(opaque);
                                        uint32_t raw;
                                        if (!c.config.read(c.config.context, c.address, o, w, raw))
                                            return false;
                                        v = raw;
                                        return true;
                                    }};
        if (matches_host(f)) {
            if (host_index != SIZE_MAX || !survey_n100_graphics_host(reader, host))
                return false;
            host_index = i;
        } else {
            if (gpu_index != SIZE_MAX || !survey_n100_graphics(reader, gpu))
                return false;
            gpu_index = i;
        }
    }
    iommu::Scope scope;
    size_t count = 0;
    if (host_index == SIZE_MAX || gpu_index == SIZE_MAX)
        return false;
    const auto& host_fn = inventory.functions[host_index];
    const auto& gpu_fn = inventory.functions[gpu_index];
    // The stolen-memory registers describe the integrated GPU on this root.
    if (host_fn.parent != SIZE_MAX || gpu_fn.parent != SIZE_MAX ||
        host_fn.address.segment != gpu_fn.address.segment || host_fn.address.bus != gpu_fn.address.bus ||
        iommu::inspect_intel_route(acpi::platform().io, inventory, config, gpu_index, scope,
                                   &reserved, 1, count) != iommu::ScopeError::none ||
        count != 1 || !n100_graphics_reserved_layout(gpu, host, reserved.begin, reserved.end))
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
    constexpr uint64_t table_bytes = 8u << 20;
    const auto& frame = boot.framebuffer();
    if (!registers || registers > UINT64_MAX - 2 * table_bytes || !frame.bytes ||
        frame.address < aperture || frame.address - aperture >= (256u << 20) ||
        frame.bytes > (256u << 20) - (frame.address - aperture))
        return false;
    const auto map = memory::map_device({registers + table_bytes}, table_bytes / 4096,
                                        memory::Access::read_only);
    if (!map.base)
        return false;

    struct Context {
        uintptr_t base;
        uint64_t deadline;
    } c{reinterpret_cast<uintptr_t>(map.base), clock::now() + 10000000000ull};

    const RegisterReader reader{&c, [](void* opaque, unsigned o, unsigned w, uint64_t& v) {
                                    const auto& c = *static_cast<Context*>(opaque);
                                    if (w != 8 || (o & 7) || o >= (8u << 20) ||
                                        (!(o & 4095) && clock::now() >= c.deadline))
                                        return false;
                                    v = *reinterpret_cast<volatile uint64_t*>(c.base + o);
                                    return true;
                                }};
    GraphicsTranslationSnapshot result;
    const bool valid =
        survey_n100_graphics_translations(reader, table_bytes, reserved.begin, reserved.end,
                                          frame.address - aperture, frame.bytes, result);
    if (!memory::unmap_device(map))
        debug::panic("n100-handoff", "graphics alias retirement failed");
    KLOG(info, "n100-handoff", "graphics present=%u outside=%u unsupported=%u missing=%u",
         result.present, result.outside, result.unsupported, result.framebuffer_missing);
    return valid && result.present && !result.outside && !result.unsupported &&
           !result.framebuffer_missing;
}
}
