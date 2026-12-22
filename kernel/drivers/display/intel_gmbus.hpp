// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

namespace kernel::device::intel_display::gmbus {

// i915 v6.12 intel_gmbus_regs.h and intel_gmbus.c (MIT, Intel Corporation).
constexpr unsigned bus_select = 0x100 / 4, command = 0x104 / 4;
constexpr unsigned status = 0x108 / 4, data = 0x10c / 4;
constexpr uint32_t clear_error = 1u << 31, ready = 1u << 30;
constexpr uint32_t wait_cycle = 1u << 25, index_cycle = 2u << 25, stop_cycle = 4u << 25;
constexpr uint32_t wait_phase = 1u << 14, stall = 1u << 13, data_ready = 1u << 11;
constexpr uint32_t nak = 1u << 10, active = 1u << 9;

enum class Transfer { done, nak, timeout };

/** Issue an E-DDC transaction on an idle bus. Read and write are indexed
 * DWORD MMIO accessors, and wait supplies the controller's timed status
 * read. Keeping timing outside this sequence allows deterministic replay. */
template <class Read, class Write, class Wait>
Transfer read_block(Read read, Write write, Wait wait, unsigned pin, unsigned number,
                    uint8_t* result) {
    const auto saved_bus = read(bus_select);
    if (saved_bus == UINT32_MAX || (read(status) & active))
        return Transfer::timeout;

    write(bus_select, pin);
    Transfer state = Transfer::done;
    if (number >= 2) {
        // E-DDC block numbers above one use the segment pointer before
        // the indexed read, within the same I²C transaction.
        write(data, number / 2);
        write(command, ready | wait_cycle | (1u << 16) | (0x30u << 1));
        state = wait(wait_phase, wait_phase, true);
    }
    if (state == Transfer::done) {
        write(command, ready | wait_cycle | index_cycle | (128u << 16) | ((number & 1u) << 15) |
                           (0x50u << 1) | 1);
        for (unsigned i = 0; i < 128; i += 4) {
            state = wait(data_ready, data_ready, true);
            if (state != Transfer::done)
                break;
            const auto word = read(data);
            for (unsigned j = 0; j < 4; ++j)
                result[i + j] = uint8_t(word >> (8 * j));
        }
        if (state == Transfer::done)
            state = wait(wait_phase, wait_phase, true);
    }
    if (state == Transfer::done)
        write(command, ready | stop_cycle);
    if (state != Transfer::timeout && wait(active, 0, false) != Transfer::done)
        state = Transfer::timeout;
    if (state == Transfer::nak) {
        write(command, clear_error);
        write(command, 0);
    }
    // The controller may have stalled mid-message. Disable GMBUS rather
    // than selecting another pin while a timed-out command still owns it.
    write(bus_select, state == Transfer::timeout ? 0 : saved_bus);
    return state;
}

}
