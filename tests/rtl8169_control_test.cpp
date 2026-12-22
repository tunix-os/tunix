// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/rtl8169.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
using namespace kernel::device;

struct Fixture {
    uint8_t bytes[4096]{};
    unsigned reads = 0, fail_read = 0, fail_write = 0;
    uint64_t time = 0;
    bool stuck_fifo = false, stuck_reset = false, frozen = false;

    struct Write {
        unsigned offset, width, value;
    };

    std::vector<Write> writes;

    void put(unsigned at, unsigned width, uint32_t value) {
        for (unsigned n = 0; n < width; ++n)
            bytes[at + n] = value >> (8 * n);
    }

    Fixture() {
        put(0x40, 4, 0x54100800);
        put(0x37, 1, 0x0c);
        put(0xd3, 1, 0x30);
    }

    rtl8169::Io io() {
        return {this,
                [](void* p, unsigned at, unsigned width, uint32_t& value) {
                    auto& f = *static_cast<Fixture*>(p);
                    assert((width == 1 || width == 2 || width == 4) && at + width <= 4096 &&
                           !(at % width));
                    if (++f.reads == f.fail_read)
                        return false;
                    value = 0;
                    for (unsigned n = 0; n < width; ++n)
                        value |= uint32_t(f.bytes[at + n]) << (8 * n);
                    if (f.stuck_fifo && at == 0x40)
                        value &= ~(1u << 11);
                    return true;
                },
                [](void* p, unsigned at, unsigned width, uint32_t value) {
                    auto& f = *static_cast<Fixture*>(p);
                    assert((width == 1 || width == 2 || width == 4) && at + width <= 4096 &&
                           !(at % width));
                    f.writes.push_back({at, width, value});
                    // Model a write that reached hardware before reporting failure.
                    f.put(at, width, value);
                    if (at == 0x37 && !f.stuck_reset)
                        f.put(at, width, 0);
                    return f.writes.size() != f.fail_write;
                },
                [](void* p) { return static_cast<Fixture*>(p)->time; },
                [](void* p) {
                    auto& f = *static_cast<Fixture*>(p);
                    if (!f.frozen)
                        f.time += 100000;
                }};
    }
};

int main() {
    Fixture okay;
    ControllerStop result;
    assert(rtl8169::stop(okay.io(), result) && result.state == StopState::stopped);
    assert(result.published && okay.time >= 2000000);
    const auto read_count = okay.reads;
    const auto write_count = okay.writes.size();
    assert(okay.writes[0].offset == 0x3c && okay.writes[0].width == 2);
    bool reset = false;
    for (const auto& w : okay.writes)
        if (w.offset == 0x37) {
            assert(w.width == 1 && w.value == 0x10);
            reset = true;
        }
    assert(reset);
    assert(!rtl8169::stop(okay.io(), result) && okay.writes.size() == write_count);
    for (unsigned n = 1; n <= read_count; ++n) {
        Fixture f;
        f.fail_read = n;
        ControllerStop s;
        assert(!rtl8169::stop(f.io(), s));
        assert(s.state == (f.writes.empty() ? StopState::refused : StopState::retained));
    }
    for (unsigned n = 1; n <= write_count; ++n) {
        Fixture f;
        f.fail_write = n;
        ControllerStop s;
        assert(!rtl8169::stop(f.io(), s) && s.state == StopState::retained && s.published);
    }
    for (bool fifo : {true, false}) {
        Fixture f;
        f.stuck_fifo = fifo;
        f.stuck_reset = !fifo;
        ControllerStop s;
        assert(!rtl8169::stop(f.io(), s) && s.error == StopError::timeout &&
               s.state == StopState::retained);
        if (fifo)
            for (const auto& w : f.writes)
                assert(w.offset != 0x37);
    }
    Fixture bad;
    bad.put(0x40, 4, 0x54000000);
    ControllerStop unsupported;
    assert(!rtl8169::stop(bad.io(), unsupported) && bad.writes.empty());
    Fixture absent;
    absent.put(0x40, 4, UINT32_MAX);
    ControllerStop missing;
    assert(!rtl8169::stop(absent.io(), missing) && absent.writes.empty());
    Fixture frozen;
    frozen.frozen = true;
    ControllerStop stopped_clock;
    assert(!rtl8169::stop(frozen.io(), stopped_clock) && stopped_clock.error == StopError::timeout);
    Fixture inactive;
    inactive.put(0x37, 1, 0);
    inactive.stuck_fifo = true;
    ControllerStop idle;
    assert(rtl8169::stop(inactive.io(), idle));
    std::puts(
        "PASS: RTL8168H width-correct stop, FIFO/reset deadlines and retained failure matrix");
}
