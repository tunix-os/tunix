// SPDX-License-Identifier: MIT
// Adapted from Linux v6.12 i915 intel_dpll_mgr.c (Copyright Intel Corporation).
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense,
// and/or sell copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
// DEALINGS IN THE SOFTWARE.
#pragma once

#include <stdint.h>

namespace kernel::device::intel_display {

struct ComboDpll {
    uint32_t cfgcr0{}, cfgcr1{};
};

constexpr unsigned crystal_khz(uint32_t dssm) {
    switch (dssm >> 29) {
    case 0: return 24000;
    case 1: return 19200;
    case 2: return 38400;
    default: return 0;
    }
}

/** Read the TMDS character rate from the ADL-N combo PLL state. This is
 * also the pixel rate for a progressive, non-repeated 8-bpc RGB signal. */
constexpr unsigned tmds_clock_khz(ComboDpll config, unsigned crystal) {
    unsigned p = (config.cfgcr1 >> 2) & 15;
    unsigned k = (config.cfgcr1 >> 6) & 7;
    const unsigned q = config.cfgcr1 & (1u << 9) ? (config.cfgcr1 >> 10) & 255 : 1;
    switch (p) {
    case 1: p = 2; break;
    case 2: p = 3; break;
    case 4: p = 5; break;
    case 8: p = 7; break;
    default: return 0;
    }
    if (k == 4)
        k = 3;
    else if (k != 1 && k != 2)
        return 0;
    if (!q || (q > 1 && k != 2) || (config.cfgcr0 & ~0x1ffffffu))
        return 0;

    // ICL+ halves 38.4 MHz before the DCO. ADL-P family workaround
    // 22010492432 also halves the fraction stored in the register.
    const auto ref = crystal == 38400 ? 19200 : crystal;
    const auto fraction = (config.cfgcr0 >> 10) * (crystal == 38400 ? 2 : 1);
    const auto dco = uint64_t(config.cfgcr0 & 1023u) * ref + uint64_t(fraction) * ref / 32768;
    if (dco < 7997998 || dco > 10000000)
        return 0;
    const auto divider = p * q * k * 5;
    return (dco + divider / 2) / divider;
}

/** Compute the upstream combo PLL configuration before any register writes.
 * Link limits and shared-clock ownership are the caller's responsibility. */
constexpr bool plan_combo_dpll(unsigned port_clock, unsigned crystal, ComboDpll& config) {
    if (!port_clock || (crystal != 19200 && crystal != 24000 && crystal != 38400))
        return false;
    constexpr unsigned dividers[]{2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 30, 32,
        36, 40, 42, 44, 48, 50, 52, 54, 56, 60, 64, 66, 68, 70, 72, 76, 78, 80, 84, 88,
        90, 92, 96, 98, 100, 102, 3, 5, 7, 9, 15, 21};
    constexpr unsigned minimum = 7998000, maximum = 10000000;
    constexpr unsigned center = (minimum + maximum) / 2;
    unsigned deviation = UINT32_MAX, best = 0, dco = 0;
    for (const auto divisor : dividers) {
        const auto frequency = uint64_t(port_clock) * 5 * divisor;
        if (frequency < minimum || frequency > maximum)
            continue;
        const auto delta = frequency < center ? center - frequency : frequency - center;
        if (delta < deviation) {
            deviation = delta;
            best = divisor;
            dco = frequency;
        }
    }
    if (!best)
        return false;

    unsigned p = best, q = 1, k = 1;
    if (!(best & 1) && best != 2) {
        k = 2;
        if (best % 4 == 0)
            p = 2;
        else if (best % 6 == 0)
            p = 3;
        else if (best % 10 == 0)
            p = 5;
        else
            p = 7;
        q = best / (p * k);
    } else if (best > 7) {
        p = best / 3;
        k = 3;
    }
    const auto ref = crystal == 38400 ? 19200 : crystal;
    const auto fixed = (uint64_t(dco) << 15) / ref;
    const uint32_t nominal = fixed & 0x7fff;
    const uint32_t fraction = crystal == 38400 ? (nominal + 1) / 2 : nominal;
    const unsigned p_code = p == 2 ? 1 : p == 3 ? 2 : p == 5 ? 4 : 8;
    config.cfgcr0 = uint32_t(fixed >> 15) | (fraction << 10);
    config.cfgcr1 = (q << 10) | (q > 1 ? 1u << 9 : 0) | (1u << (k + 5)) | (p_code << 2);
    return true;
}

}
