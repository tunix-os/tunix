// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "screen.hpp"

namespace terminal_service {
/** Owner-confined blink clock. Output/movement/style changes restart a visible
 * half-second phase. Missed deadlines skip directly to the current phase; no
 * catch-up loop, allocation, kernel timer or per-terminal thread is needed.
 * @see [Cursor policy](terminal-screen.md) */
class CursorBlink {
    uint64_t epoch_ = 0, activity_ = UINT64_MAX; ///< Visible-phase origin and last output revision.
    unsigned position_ = UINT32_MAX, shape_ = TU_CURSOR_NONE;
    bool visible_ = false, blink_ = false;

public:
    static constexpr uint64_t interval = 500000000; ///< Nanoseconds in each on/off phase.

    uint64_t next_phase = UINT64_MAX; ///< Deadline corresponding to the last drawn phase.

    /// Return the current cell, or the cell count when hidden; never mutate canonical text.
    unsigned position(const auto& screen, uint64_t now) {
        const auto position = screen.row * screen.width + screen.column;
        if (activity_ != screen.activity || position_ != position ||
            shape_ != screen.cursor_shape || visible_ != screen.visible ||
            blink_ != screen.cursor_blink || now < epoch_) {
            epoch_ = now;
            activity_ = screen.activity;
            position_ = position;
            shape_ = screen.cursor_shape;
            visible_ = screen.visible;
            blink_ = screen.cursor_blink;
        }
        next_phase = visible_ && blink_ ? now + interval - (now - epoch_) % interval : UINT64_MAX;
        return !visible_ || (blink_ && ((now - epoch_) / interval & 1))
                   ? screen.width * screen.height
                   : position_;
    }
};
}
