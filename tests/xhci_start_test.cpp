// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_start.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;

struct Model {
    uint32_t words[4096]{};
    unsigned writes = 0, reads = 0, fail_write = 0, fail_read = 0;
    uint64_t ticks = 0;
    bool stuck = false, enabled = false;

    usb::xhci::RunGate gate() {
        return {this, [](void* p) {
                    auto& m = *static_cast<Model*>(p);
                    assert(m.words[0x44 / 4] & 1); // Halted and reset complete.
                    assert(!(m.words[0x40 / 4] & 3));
                    m.enabled = true;
                    return true;
                }};
    }

    Model() {
        words[0] = 0x1000040;
        words[1] = (4u << 24) | (1u << 8) | 32;
        words[4] = 1;
        words[5] = 0x2000;
        words[6] = 0x1000;
        words[0x48 / 4] = 1;
        words[0x44 / 4] = 1;
    }

    device::ControllerControl io() {
        return {{this, sizeof(words),
                 [](void* p, uint32_t at, uint32_t& value) {
                     auto& m = *static_cast<Model*>(p);
                     assert(at < sizeof(m.words) && !(at & 3));
                     if (++m.reads == m.fail_read)
                         return false;
                     value = m.words[at / 4];
                     return true;
                 }},
                [](void* p, uint32_t at, uint32_t value) {
                    auto& m = *static_cast<Model*>(p);
                    assert(at < sizeof(m.words) && !(at & 3));
                    if (++m.writes == m.fail_write)
                        return false;
                    m.words[at / 4] = value;
                    if ((at == 0x40 && (value & 1)) || at == 0x1030 || at == 0x1034)
                        assert(m.enabled);
                    if (at == 0x40 && !m.stuck) {
                        if (value & 2)
                            m.words[at / 4] = 0;
                        m.words[0x44 / 4] = (value & 1) ? 0 : 1;
                    }
                    return true;
                },
                [](void* p) { return static_cast<Model*>(p)->ticks; },
                [](void* p) { static_cast<Model*>(p)->ticks += 100000000; }};
    }
};

int main() {
    using namespace usb::xhci;
    Model good;
    Capability c;
    assert(inspect(good.io().registers, c));
    good.reads = 0;
    BootMemory memory{0x10000, 0x11000, 0x12000, 0x13000, 256, 8};
    ControllerStart out;
    assert(start(good.io(), c, memory, out, good.gate()));
    assert(good.words[0x70 / 4] == memory.dcbaa);
    assert(good.words[0x58 / 4] == (memory.commands | 1));
    assert(good.words[0x1030 / 4] == memory.erst);
    assert(good.words[0x1038 / 4] == memory.events);
    assert(good.words[0x1028 / 4] == 1);
    assert(out.transition.published && !out.failed_offset);
    assert(!start(good.io(), c, memory, out, good.gate()));
    for (unsigned i = 1; i <= good.writes; ++i) {
        Model m;
        m.fail_write = i;
        ControllerStart failed;
        assert(!start(m.io(), c, memory, failed, m.gate()));
        assert(failed.transition.state == device::StopState::retained);
    }
    Model denied;
    ControllerStart denied_out;
    assert(!start(denied.io(), c, memory, denied_out, {nullptr, [](void*) { return false; }}));
    assert(!(denied.words[0x40 / 4] & 1));
    assert(denied_out.transition.state == device::StopState::retained);
    for (unsigned i = 1; i <= good.reads; ++i) {
        Model m;
        m.fail_read = i;
        ControllerStart failed;
        assert(!start(m.io(), c, memory, failed, m.gate()));
    }
    Model running;
    running.words[0x40 / 4] = 1;
    running.words[0x44 / 4] = 0;
    ControllerStart refused;
    assert(!start(running.io(), c, memory, refused, running.gate()) && !running.writes);
    Model stuck;
    stuck.stuck = true;
    ControllerStart timed;
    assert(!start(stuck.io(), c, memory, timed, stuck.gate()));
    assert(timed.transition.error == device::StopError::timeout && timed.transition.published);

    auto multiple = memory;
    multiple.event_segments = 2;
    multiple.erst += 4096;
    Model single;
    ControllerStart exceeded;
    assert(!start(single.io(), c, multiple, exceeded, single.gate()) && !single.writes);
    Model dual;
    dual.words[2] = 1u << 4; // HCSPARAMS2: 2^1 ERST entries.
    Capability dual_capacity;
    assert(inspect(dual.io().registers, dual_capacity) && dual_capacity.event_segments == 2);
    ControllerStart admitted;
    assert(start(dual.io(), dual_capacity, multiple, admitted, dual.gate()));
    assert(dual.words[0x1028 / 4] == 2 && dual.words[0x1038 / 4] == multiple.events);
    puts("PASS: xHCI startup ordering, running-controller refusal and retained reset failures");
}
