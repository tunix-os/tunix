// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <stdint.h>

/** One software frame clock per output. Only the Wayland loop updates it.
 * These outputs report retirement but have no hardware vblank timestamp. */
struct NativePacing {
    uint64_t feedback_ns; ///< Most recent fresh input response, monotonic ns.
    bool after_present;   ///< Advance the timer once the current frame retires.
};

static inline uint64_t frame_period_ns(int32_t refresh_mhz) {
    // Retain the compositor's 60 Hz fallback for modes without a rate.
    return 1000000000000ull / (refresh_mhz > 0 ? refresh_mhz : 60000);
}

/** Return true to shorten an armed timer. While a frame is in flight,
 * remember the request instead. All timestamps use the same monotonic clock. */
static inline bool advance_feedback(struct NativePacing* pacing, uint64_t period_ns,
                                    uint64_t started_ns, uint64_t pressed_ns, uint64_t now_ns,
                                    bool in_flight) {
    if (!pressed_ns || now_ns - pressed_ns >= period_ns)
        return false;

    // Only the leading edge of a burst may advance the timer. Key repeat
    // must not keep an output running unpaced. Never postpone a nearer tick.
    const uint64_t previous = pacing->feedback_ns;
    pacing->feedback_ns = now_ns;
    const uint64_t elapsed = now_ns - started_ns;
    if ((previous && now_ns - previous < period_ns) || elapsed >= period_ns ||
        period_ns - elapsed <= 1000000)
        return false;
    pacing->after_present = in_flight;
    return !in_flight;
}

/** Consume any pending advance on retirement. Round up to whole milliseconds.
 * A zero timer delay in libwayland would disable the next frame entirely. */
static inline int next_frame_delay_ms(struct NativePacing* pacing, uint64_t period_ns,
                                      uint64_t elapsed_ns) {
    const bool advance = pacing->after_present;
    pacing->after_present = false;
    if (advance || elapsed_ns >= period_ns)
        return 1;
    return (period_ns - elapsed_ns + 999999) / 1000000;
}
