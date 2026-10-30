#pragma once
#include <kernel/drivers/handoff.hpp>

namespace kernel::device::handoff {
inline bool read(ControllerReader io, uint32_t offset, uint32_t& value) {
    return io.read && io.bytes >= 4 && !(offset & 3) && offset <= io.bytes - 4 &&
           io.read(io.context, offset, value) && value != UINT32_MAX;
}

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

    bool sample(uint32_t offset, uint32_t& value) {
        return read(io.registers, offset, value) || fail(StopError::read);
    }

    bool poll(uint32_t offset, uint32_t mask, uint32_t expected, uint32_t fatal, uint64_t timeout) {
        const auto start = io.now(io.registers.context);
        // The iteration cap also contains a broken clock or a test transport
        // whose pause callback fails to advance time.
        for (unsigned i = 0; i < 100000; ++i) {
            uint32_t status;
            if (!sample(offset, status))
                return false;
            result.last_status = status;
            if (status & fatal)
                return fail(StopError::fatal);
            if ((status & mask) == expected)
                return true;
            const auto now = io.now(io.registers.context);
            if (now < start || now - start >= timeout)
                return fail(StopError::timeout);
            io.pause(io.registers.context);
        }
        return fail(StopError::timeout);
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
