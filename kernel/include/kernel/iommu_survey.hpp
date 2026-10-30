#pragma once
#include <stdint.h>

namespace kernel::iommu {
// No write callback: this interface can collect evidence, never transfer ownership.
struct RegisterReader {
    void* context;
    bool (*read)(void*, unsigned offset, unsigned width, uint64_t&);
};
struct IntelSnapshot {
    uint32_t version = 0, status = 0, fault_status = 0;
    uint64_t capability = 0, extended = 0, root = 0, queue = 0, interrupts = 0;
    bool firmware_active() const { return status & 0xff800000u; }
};
// Samples immutable capabilities and stable engine controls, not live queues or
// fault records. A changing status/root/table pointer rejects the snapshot.
bool survey_intel(RegisterReader, IntelSnapshot&);

// Read-only adapter for the reviewed N100 graphics identity (8086:46d1).
// Config-space evidence only: no GGTT walk, MMIO reads, BAR sizing or writes.
// DSM is data stolen memory, not necessarily the complete graphics RMRR.
struct GraphicsSnapshot {
    uint32_t command = 0, control = 0, base_low = 0, base_high = 0;
    uint32_t bars[4]{};
    uint64_t data_begin = 0, data_end = 0;
};
bool survey_n100_graphics(RegisterReader, GraphicsSnapshot&);
struct GraphicsHostSnapshot {
    uint32_t control = 0, data = 0, gtt = 0, tseg = 0, low_top = 0;
};
// Companion 8086:461c host-bridge registers; report raw values until they
// have been reconciled with the GPU, RMRR and firmware memory-map evidence.
bool survey_n100_graphics_host(RegisterReader, GraphicsHostSnapshot&);
// Necessary layout agreement only. Does not prove live GGTT entries, device
// quiescence, firmware release or group isolation and grants no DMA authority.
bool n100_graphics_reserved_layout(const GraphicsSnapshot&, const GraphicsHostSnapshot&,
                                  uint64_t reserved_begin, uint64_t reserved_end);
struct GraphicsTranslationSnapshot {
    uint64_t present = 0, outside = 0, unsupported = 0, framebuffer_missing = 0;
    uint64_t first_outside_index = 0, first_outside_entry = 0;
};
// Bounded Gen12 GGTT evidence. Double-read each entry; this is not an atomic
// snapshot or proof that firmware/SMM cannot later change translations.
bool survey_n100_graphics_translations(RegisterReader, unsigned table_bytes,
    uint64_t reserved_begin, uint64_t reserved_end, uint64_t framebuffer_offset,
    uint64_t framebuffer_bytes, GraphicsTranslationSnapshot&);
}
