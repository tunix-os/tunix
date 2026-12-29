// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::audio {
/** Playback fed by an independent clock, e.g. a microphone on a different
 * interface. The application primes half its ring before starting. Filter
 * occupancy over half a second so packetization and IRQ jitter are not pitch
 * modulation. Limit slew to 500 ppm per second, trim to one part per thousand.
 * A stopped producer still produces an xrun, never seconds of slowed playback.
 */
struct ClockServo {
    double filtered{}, trim{};

    int32_t update(uint32_t available, uint32_t capacity, uint32_t frames, uint32_t rate) {
        const double dt = double(frames) / rate;
        const double offset = (2.0 * available - capacity) / capacity;
        filtered += (offset - filtered) * dt / (dt + 0.5);
        const auto wanted = filtered * 4000;
        const double step = dt * 500;
        trim = wanted < trim - step ? trim - step : wanted > trim + step ? trim + step : wanted;
        trim = trim < -1000 ? -1000 : trim > 1000 ? 1000 : trim;
        return int32_t(trim);
    }
};

/** Device queue lead in whole periods. Geometry comes from the backend.
 * Raise the low-water mark on repeated starvation or device xrun evidence.
 * Require five seconds of uninterrupted progress before probing lower.
 * A delayed control request alone is never evidence of a missed period.
 */
class Lead {
    uint32_t minimum_{}, maximum_{}, period_{}, target_{};
    uint64_t position_{}, xruns_{}, stable_{};
    bool low_{};

public:
    uint32_t reset(uint32_t capacity, uint32_t period) {
        period_ = period;
        maximum_ = capacity / period;
        minimum_ = maximum_ < 2 ? maximum_ : 2;
        target_ = maximum_ < 3 ? minimum_ : 3;
        idle();
        return target_ * period_;
    }

    void idle() {
        stable_ = position_ = 0;
        low_ = false;
    }

    uint32_t observe(uint64_t position, uint64_t xruns, uint32_t queued, uint64_t time) {
        if (position_ != position) {
            const bool drained = position_ && queued < period_;
            if (!position_ || drained || xruns != xruns_)
                stable_ = time;
            if (position_ && ((drained && low_) || xruns != xruns_)) {
                if (target_ < maximum_)
                    ++target_;
                low_ = false;
            } else {
                low_ = drained;
                if (time > stable_ && time - stable_ >= 5000000000) {
                    if (target_ > minimum_)
                        --target_;
                    stable_ = time;
                }
            }
            position_ = position;
            xruns_ = xruns;
        }
        return target_ * period_;
    }
};
} // namespace tunix::audio
