// SPDX-License-Identifier: GPL-2.0-only
// Hardware sequencing adapted from Linux v6.18 r8169_main.c:
// Copyright (c) 2002 ShuChen <shuchen@realtek.com.tw>
// Copyright (c) 2003-2007 Francois Romieu <romieu@fr.zoreil.com>
// Copyright (c) a lot of people too. Please respect their work.
// Original path/commit and native adaptation are documented in docs/rtl8169.md.
#include <kernel/drivers/rtl8169.hpp>
#include <tunix/hardware/rtl8169.hpp>

namespace kernel::device::rtl8169 {
namespace {
struct Transition {
    Io io;
    ControllerStop& result;

    bool fail(StopError error) {
        result.error = error;
        result.state = result.published ? StopState::retained : StopState::refused;
        return false;
    }

    bool read(unsigned offset, unsigned width, uint32_t& value) {
        if (!io.read(io.context, offset, width, value))
            return fail(StopError::read);
        const auto absent = width == 1 ? 0xffu : width == 2 ? 0xffffu : UINT32_MAX;
        return value != absent || fail(StopError::read);
    }

    bool write(unsigned offset, unsigned width, uint32_t value) {
        // A failed callback may already have reached hardware. Never roll back
        // this latch or return the backing to an allocator on that uncertainty.
        result.published = true;
        result.state = StopState::retained;
        return io.write(io.context, offset, width, value) || fail(StopError::write);
    }

    bool delay(uint64_t duration) {
        const auto start = io.now(io.context);
        for (unsigned n = 0; n < 100000; ++n) {
            const auto now = io.now(io.context);
            if (now < start)
                return fail(StopError::timeout);
            if (now - start >= duration)
                return true;
            io.pause(io.context);
        }
        return fail(StopError::timeout);
    }

    bool poll(unsigned offset, unsigned width, uint32_t mask, uint32_t expected) {
        const auto start = io.now(io.context);
        for (unsigned n = 0; n < 100000; ++n) {
            uint32_t value;
            if (!read(offset, width, value))
                return false;
            result.last_status = value;
            if ((value & mask) == expected)
                return true;
            const auto now = io.now(io.context);
            if (now < start || now - start >= 100000000)
                return fail(StopError::timeout);
            io.pause(io.context);
        }
        return fail(StopError::timeout);
    }
};
}

bool stop(Io io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    if (!io.read || !io.write || !io.now || !io.pause)
        return t.fail(StopError::invalid);
    uint32_t tx, command, rx, misc;
    // Validate silicon before the first write, including on preparation retry.
    if (!t.read(0x40, 4, tx) || !tunix::rtl8169::supported_xid(tx))
        return result.error != StopError::none ? false : t.fail(StopError::invalid);
    if (!t.read(0x37, 1, command) || (command & 0x10))
        return result.error != StopError::none ? false : t.fail(StopError::changed);
    if (!t.read(0x44, 4, rx) || !t.read(0xf0, 4, misc))
        return false;
    if (!t.write(0x3c, 2, 0) || !t.write(0x44, 4, rx & ~0x3fu) ||
        !t.write(0xf0, 4, misc | (1u << 19)) || !t.delay(2000000))
        return false;
    // RXDV gating prevents new receive work while existing TX/RX FIFOs empty.
    // An inactive engine has no queued work; its power-on FIFO flags may be zero.
    if ((command & 0x0c) && (!t.poll(0x40, 4, 1u << 11, 1u << 11) || !t.poll(0xd3, 1, 0x30, 0x30)))
        return false;
    if (!t.write(0x37, 1, 0x10) || !t.poll(0x37, 1, 0x1c, 0) || !t.write(0x3c, 2, 0) ||
        !t.write(0x3e, 2, 0xffff))
        return false;
    uint32_t mask;
    if (!t.read(0x3c, 2, mask) || mask)
        return t.fail(StopError::changed);
    result.state = StopState::stopped;
    return true;
}
}
