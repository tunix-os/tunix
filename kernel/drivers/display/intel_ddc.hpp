// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace kernel::device::intel_display {

struct DdcRoute {
    unsigned pin{};
    unsigned max_tmds_khz{}; ///< Zero selects the GPU's platform limit.
};

/** Read the Alder Lake-N combo DDI's GMBUS pin and optional TMDS limit
 * from its VBT child. An absent, unsupported or ambiguous route has pin zero. */
DdcRoute adln_ddc_route(const uint8_t* vbt, size_t length, unsigned port);

/** Optional DDC access for the inherited combo HDMI/DVI link. The adapter
 * lock serializes transfers. No other I²C targets are exposed to the driver. */
struct Ddc {
    volatile uint32_t* registers{};
    DdcRoute route;

    void discover(uint32_t opregion, uint64_t bar, unsigned ddi);
    bool read(unsigned block, uint8_t* result) const;
};

}
