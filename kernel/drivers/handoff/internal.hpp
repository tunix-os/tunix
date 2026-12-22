// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/drivers/handoff.hpp>

namespace kernel::device::handoff {
enum class AllOnes { inaccessible, valid_bitmap };

inline bool read(ControllerReader io, uint32_t offset, uint32_t& value,
                 AllOnes ones = AllOnes::inaccessible) {
    return io.read && io.bytes >= 4 && !(offset & 3) && offset <= io.bytes - 4 &&
           io.read(io.context, offset, value) &&
           (value != UINT32_MAX || ones == AllOnes::valid_bitmap);
}

// Fast MMIO must not shorten a hardware deadline. Bound stationary samples
// separately so a failed clock cannot strand a controller transition.
struct PollDeadline {
    uint64_t start, previous, timeout;
    unsigned stationary = 0;

    PollDeadline(uint64_t now, uint64_t duration) : start(now), previous(now), timeout(duration) {}

    bool expired(uint64_t now) {
        stationary = now == previous ? stationary + 1 : 0;
        const bool expired = now < previous || now - start >= timeout || stationary == 100000;
        previous = now;
        return expired;
    }
};

struct Transition {
    ControllerControl io;
    ControllerStop& result;

    bool fail(StopError error) {
        result.error = error;
        result.state = result.published ? StopState::retained : StopState::refused;
        return false;
    }

    bool write(uint32_t offset, uint32_t value) {
        result.published = true;
        result.state = StopState::retained;
        return io.write(io.registers.context, offset, value) || fail(StopError::write);
    }

    bool sample(uint32_t offset, uint32_t& value, AllOnes ones = AllOnes::inaccessible) {
        return read(io.registers, offset, value, ones) || fail(StopError::read);
    }

    bool poll(uint32_t offset, uint32_t mask, uint32_t expected, uint32_t fatal, uint64_t timeout,
              AllOnes ones = AllOnes::inaccessible) {
        PollDeadline deadline(io.now(io.registers.context), timeout);
        for (;;) {
            uint32_t status;
            if (!sample(offset, status, ones))
                return false;
            result.last_status = status;
            if (status & fatal)
                return fail(StopError::fatal);
            if ((status & mask) == expected)
                return true;
            if (deadline.expired(io.now(io.registers.context)))
                return fail(StopError::timeout);
            io.pause(io.registers.context);
        }
    }

    bool done() {
        result.state = StopState::stopped;
        return true;
    }
};

inline bool valid(ControllerControl io) {
    return io.registers.read && io.write && io.now && io.pause;
}
}
