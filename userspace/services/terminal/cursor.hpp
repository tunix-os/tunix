#pragma once
#include "screen.hpp"

namespace terminal_service {
/** Owner-confined blink clock. Output/movement/style changes restart a visible
 * half-second phase. Missed deadlines skip directly to the current phase; no
 * catch-up loop, allocation, kernel timer or per-terminal thread is needed.
 * @see [Cursor policy](terminal-screen.md) */
class CursorBlink {
    uint64_t epoch_ = 0, activity_ = UINT64_MAX; ///< Visible-phase origin and last output revision.
    unsigned position_ = 2000, shape_ = TU_CURSOR_NONE;
    bool visible_ = false, blink_ = false;

public:
    static constexpr uint64_t interval = 500000000; ///< Nanoseconds in each on/off phase.

    /// Return the current cell, or 2000 when hidden; never mutate canonical text.
    unsigned position(const Screen& screen, uint64_t now) {
        const auto position = screen.row * Screen::width + screen.column;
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
        return !visible_ || (blink_ && ((now - epoch_) / interval & 1)) ? 2000 : position_;
    }
};
}
