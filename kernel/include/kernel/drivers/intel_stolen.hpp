#pragma once
#include <kernel/iommu_survey.hpp>
#include <kernel/iommu_scope.hpp>

namespace kernel::device::intel_gop {
using iommu::RegisterReader;

/// Alder Lake-N register layout consumed by the stolen-memory and GGTT reader.
inline bool matches_gpu(const pci::Function& f) {
    return f.vendor == 0x8086 && f.device_id == 0x46d1 && (f.class_revision >> 8) == 0x030000;
}
inline bool matches_host(const pci::Function& f) {
    return f.vendor == 0x8086 && f.device_id == 0x461c && (f.class_revision >> 8) == 0x060000;
}
inline constexpr uint32_t bar_bytes[]{16u << 20, 0, 256u << 20, 0, 64, 0};


// Read-only adapter for the reviewed Alder Lake-N graphics identity (8086:46d1).
// Config-space evidence only: no GGTT walk, MMIO reads, BAR sizing or writes.
// DSM is data stolen memory, not necessarily the complete graphics RMRR.
struct GraphicsSnapshot {
    uint32_t command = 0, control = 0, base_low = 0, base_high = 0;
    uint32_t bars[4]{};
    uint64_t data_begin = 0, data_end = 0;
};

bool survey_adln_graphics(RegisterReader, GraphicsSnapshot&);

struct GraphicsHostSnapshot {
    uint32_t control = 0, data = 0, gtt = 0, tseg = 0, low_top = 0;
};

// Companion 8086:461c host-bridge registers; report raw values until they
// have been reconciled with the GPU, RMRR and firmware memory-map evidence.
bool survey_adln_graphics_host(RegisterReader, GraphicsHostSnapshot&);
// Necessary layout agreement only. Does not prove live GGTT entries, device
// quiescence, firmware release or group isolation and grants no DMA authority.
bool adln_graphics_reserved_layout(const GraphicsSnapshot&, const GraphicsHostSnapshot&,
                                   uint64_t reserved_begin, uint64_t reserved_end);

struct GraphicsTranslationSnapshot {
    uint64_t present = 0, outside = 0, unsupported = 0, framebuffer_missing = 0;
    uint64_t first_outside_index = 0, first_outside_entry = 0;
};

// Bounded Gen12 GGTT evidence. Double-read each entry; this is not an atomic
// snapshot or proof that firmware/SMM cannot later change translations.
bool survey_adln_graphics_translations(RegisterReader, unsigned table_bytes,
                                       uint64_t reserved_begin, uint64_t reserved_end,
                                       uint64_t framebuffer_offset, uint64_t framebuffer_bytes,
                                       GraphicsTranslationSnapshot&);
/** The integrated GPU and companion host must share a root bus. */
inline const pci::Function* companion_host(const pci::Inventory& inventory, const pci::Function& gpu) {
    if (!matches_gpu(gpu) || gpu.parent != SIZE_MAX) return nullptr;
    const pci::Function* result = nullptr;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (!matches_host(f) || f.parent != SIZE_MAX || f.address.segment != gpu.address.segment ||
            f.address.bus != gpu.address.bus) continue;
        if (result) return nullptr; // Ambiguous within this root.
        result = &f;
    }
    return result;
}

struct ConfigReader {
    pci::Config config;
    pci::Address address;
    RegisterReader reader() {
        return {this, [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
            auto& c = *static_cast<ConfigReader*>(opaque);
            uint32_t raw;
            if (!c.config.read(c.config.context, c.address, offset, width, raw)) return false;
            value = raw;
            return true;
        }};
    }
};
#if TUNIX_DIAGNOSTIC_BOOT
void report_configuration(const pci::Inventory&, size_t, pci::Config, const iommu::ReservedMemory*, size_t);
#endif
/** The reviewed stolen-memory decoder proves one contiguous reservation. */
inline bool supports_preservation(const pci::Function& f, size_t ranges, uint32_t command) {
    return matches_gpu(f) && ranges == 1 && (command & 7) == 7;
}
bool qualify_graphics(pci::Config, const pci::Inventory&, size_t index,
                      const iommu::ReservedMemory*, size_t count);
}
