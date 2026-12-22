// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>

namespace kernel::interval_timer {
constexpr uint64_t second = 1000000000, microsecond = 1000;

/** Convert a validated nonnegative public duration without wrapping. */
constexpr bool duration(tunix_timeval value, uint64_t& result) {
    if (value.tv_sec < 0 || value.tv_usec < 0 || value.tv_usec >= 1000000)
        return false;
    const auto fraction = uint64_t(value.tv_usec) * microsecond;
    if (uint64_t(value.tv_sec) > (UINT64_MAX - fraction) / second)
        return false;
    result = uint64_t(value.tv_sec) * second + fraction;
    return true;
}

/** Zero is disarmed; UINT64_MAX remains reserved by the timer/wait backend. */
constexpr bool deadline(uint64_t now, uint64_t delay, uint64_t& result) {
    if (!delay) {
        result = 0;
        return true;
    }
    if (now == UINT64_MAX || delay > UINT64_MAX - 1 - now)
        return false;
    result = now + delay;
    return true;
}

constexpr tunix_timeval public_time(uint64_t nanoseconds) {
    const auto us = nanoseconds / microsecond + (nanoseconds % microsecond != 0);
    return {int64_t(us / 1000000), int64_t(us % 1000000)};
}

/** Preserve the original periodic phase, skipping missed periods in O(1).
 * Zero means one-shot completion or an unrepresentable future deadline. */
constexpr uint64_t next(uint64_t previous, uint64_t period, uint64_t now) {
    if (!period || previous == UINT64_MAX)
        return 0;
    if (now < previous)
        return previous;
    const auto elapsed = (now - previous) / period;
    if (elapsed == UINT64_MAX || elapsed + 1 > (UINT64_MAX - 1 - previous) / period)
        return 0;
    return previous + (elapsed + 1) * period;
}

constexpr uint32_t alarm_seconds(uint64_t remaining) {
    const auto value = remaining / second + (remaining % second != 0);
    return value > UINT32_MAX ? UINT32_MAX : uint32_t(value);
}
}
