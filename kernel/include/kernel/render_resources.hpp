// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "pci_msix.hpp"
#include <tunix/render_memory.h>

namespace kernel::device {
/** CPU mappings allowed by the backend's device specification. Grant
 * admission independently checks the retained BAR and protected regions.
 * A device without a mappable aperture leaves every field zero. */
struct RenderAperture {
    uint64_t base{}, bytes{};
    uint8_t bar{}, modes{};

    enum Mode : uint8_t { write_back = 1, write_combining = 2, uncached = 4 };

    bool valid(const pci::message_table::Bar (&bars)[6], size_t page_bytes) const {
        if (!bytes)
            return !base && !bar && !modes;
        if (bar >= sizeof(bars) / sizeof(*bars) || !base || !modes ||
            (modes & ~(write_back | write_combining | uncached)) || !page_bytes ||
            base % page_bytes || bytes % page_bytes)
            return false;
        const auto& claim = bars[bar];
        return claim.memory && claim.base && claim.base <= base &&
               claim.bytes <= UINT64_MAX - claim.base && bytes <= claim.bytes &&
               base - claim.base <= claim.bytes - bytes;
    }

    /// Call after valid(). Offset and length are in bytes within the specified BAR.
    bool overlaps(const pci::message_table::Bar (&bars)[6], unsigned index, uint64_t offset,
                  uint64_t length) const {
        if (!bytes || bar != index || !length)
            return false;
        const auto start = base - bars[bar].base;
        return offset >= start ? offset - start < bytes : start - offset < length;
    }

    bool permits(uint32_t operation) const {
        switch (operation) {
        case TU_RENDER_WINDOW_OFFER_WB:
            return modes & write_back;
        case TU_RENDER_WINDOW_OFFER_WC:
            return modes & write_combining;
        case TU_RENDER_WINDOW_OFFER_UC:
            return modes & uncached;
        default:
            return operation == TU_RENDER_WINDOW_INFO || operation == TU_RENDER_WINDOW_WITHDRAW;
        }
    }
};

/** Discovered while bus mastering is disabled. An allocation ledger may
 * operate without either kind of direct mapping and without any display.
 * DMA capability permits new IOVA ranges beyond the entire bootstrap arena. */
struct RenderResources {
    bool allocations{}, dma{};
    RenderAperture aperture{};

    bool valid(const pci::message_table::Bar (&bars)[6], size_t page_bytes, bool graphics,
               bool bidirectional_dma) const {
        return (!allocations || graphics) && (!dma || (allocations && bidirectional_dma)) &&
               (!aperture.bytes || allocations) && aperture.valid(bars, page_bytes);
    }
};
}
