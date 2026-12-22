// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu_survey.hpp>
#include <kernel/iommu_scope.hpp>

namespace kernel::device::intel_gop {
using iommu::RegisterReader;

// Linux INTEL_ADLN_IDS. These devices share the Gen12 integrated memory
// controller programming model. Other Intel families need their own review.
constexpr bool adln_gpu_id(uint32_t id) {
    return (id & 0xffff) == 0x8086 && (id >> 16) >= 0x46d0 && (id >> 16) <= 0x46d4;
}

constexpr bool adln_host_id(uint32_t id) {
    if ((id & 0xffff) != 0x8086)
        return false;
    // Alder Lake-N system-agent IDs from coreboot's PCI device catalog.
    switch (id >> 16) {
    case 0x4617:
    case 0x461b:
    case 0x461c:
    case 0x4614:
    case 0x4618:
    case 0x4678:
    case 0x4679:
    case 0x467c:
    case 0x4677:
        return true;
    default:
        return false;
    }
}

inline bool matches_gpu(const pci::Function& f) {
    return adln_gpu_id(uint32_t(f.device_id) << 16 | f.vendor) &&
           (f.class_revision >> 8) == 0x030000;
}

inline bool matches_host(const pci::Function& f) {
    return adln_host_id(uint32_t(f.device_id) << 16 | f.vendor) &&
           (f.class_revision >> 8) == 0x060000;
}

/// Decoded PCI resources for one requester. GTTMMADR is a fixed-function
/// BAR on this IP. MSAC selects GMADR capacity and GGMS selects GGTT bytes.
struct Resources {
    static constexpr uint64_t register_bytes = 16ull << 20, table_offset = 8ull << 20;
    uint64_t registers{}, aperture{}, aperture_bytes{};
    static constexpr unsigned legacy_io_bytes = 64;
    unsigned table_bytes{};
    uint16_t legacy_io{};
    bool operator==(const Resources&) const = default;
};

struct GraphicsSnapshot {
    uint32_t command = 0, control = 0, base_low = 0, base_high = 0;
    uint32_t bars[4]{}, msac{};
    uint64_t data_begin = 0, data_end = 0;
};

bool decode_resources(const GraphicsSnapshot&, Resources&);
bool survey_adln_graphics(RegisterReader, GraphicsSnapshot&);

struct GraphicsHostSnapshot {
    uint32_t control = 0, data = 0, gtt = 0, tseg = 0, low_top = 0;
};

// Companion system-agent registers; report raw values until they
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
inline const pci::Function* companion_host(const pci::Inventory& inventory,
                                           const pci::Function& gpu) {
    if (!matches_gpu(gpu) || gpu.parent != SIZE_MAX)
        return nullptr;
    const pci::Function* result = nullptr;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (!matches_host(f) || f.parent != SIZE_MAX || f.address.segment != gpu.address.segment ||
            f.address.bus != gpu.address.bus)
            continue;
        if (result)
            return nullptr; // Ambiguous within this root.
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
                    if (!c.config.read(c.config.context, c.address, offset, width, raw))
                        return false;
                    value = raw;
                    return true;
                }};
    }
};
#if TUNIX_DIAGNOSTIC_BOOT
void report_configuration(const pci::Inventory&, size_t, pci::Config, const iommu::ReservedMemory*,
                          size_t);
#endif
/** Describe a locked contiguous stolen region split into disjoint RMRRs.
 * Reject gaps, overlap and additional unrelated memory. DMAR order is immaterial. */
bool reserved_span(const iommu::ReservedMemory*, size_t, iommu::ReservedMemory&);

inline bool supports_preservation(const pci::Function& f, size_t ranges, uint32_t command) {
    return matches_gpu(f) && ranges && (command & 6) == 6;
}

/// Validate the live BAR assignments against enumeration before the IOMMU
/// owner reserves them. An unassigned legacy I/O window has base zero.
bool discover_resources(pci::Config, const pci::Function&, GraphicsSnapshot&, Resources&);
bool qualify_graphics(pci::Config, const pci::Inventory&, size_t index, const Resources& claimed,
                      const iommu::ReservedMemory*, size_t count);
}
