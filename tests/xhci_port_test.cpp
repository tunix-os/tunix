// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_port.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;
using namespace kernel::usb::xhci;

struct Port {
    uint32_t status = 1 | (1u << 9), writes[2]{};
    unsigned count = 0;
    bool stuck = false;
    uint64_t time = 0, tick = 10000000, ready_at = 0;

    device::ControllerControl io() {
        return {{this, 4096,
                 [](void* p, uint32_t at, uint32_t& v) {
                     assert(at == 0x440);
                     const auto& port = *static_cast<Port*>(p);
                     v = port.status;
                     if (port.ready_at && port.time >= port.ready_at)
                         v = (v & ~16u) | 2 | (1u << 21);
                     return true;
                 }},
                [](void* p, uint32_t at, uint32_t v) {
                    assert(at == 0x440);
                    auto& m = *static_cast<Port*>(p);
                    assert(m.count < 2);
                    m.writes[m.count++] = v;
                    if ((v & 16) && !m.stuck)
                        m.status |= 2 | (1u << 21) | (3u << 10);
                    else if (v & 16)
                        m.status |= 16;
                    return true;
                },
                [](void* p) { return static_cast<Port*>(p)->time; },
                [](void* p) {
                    auto& port = *static_cast<Port*>(p);
                    port.time += port.tick;
                }};
    }
};

int main() {
    Capability c;
    c.operation = 0x40;
    c.ports = 1;
    uint32_t status;
    Port good;
    assert(reset_port(good.io(), c, 1, status));
    assert(good.writes[0] == ((1u << 9) | 16));
    assert(good.writes[1] == ((1u << 9) | (1u << 21)));
    Port slow;
    slow.stuck = true;
    slow.tick = 1000;
    slow.ready_at = 200000000;
    assert(reset_port(slow.io(), c, 1, status) && slow.time == slow.ready_at);
    Port absent;
    absent.status &= ~1u;
    assert(!reset_port(absent.io(), c, 1, status) && !absent.count);
    Port oc;
    oc.status |= 8;
    assert(!reset_port(oc.io(), c, 1, status) && !oc.count);
    Port stuck;
    stuck.stuck = true;
    assert(!reset_port(stuck.io(), c, 1, status) && stuck.count == 1);
    assert(stuck.time == 250000000);
    assert(!reset_port(good.io(), c, 0, status));
    PortProtocol p;
    p.major = 2;
    assert(speed(p, 1) == Speed::full && speed(p, 2) == Speed::low && speed(p, 3) == Speed::high);
    assert(speed(p, 4) == Speed::unknown);
    p.speed_count = 1;
    p.speeds[0] = (480u << 16) | (2u << 4) | 7;
    assert(speed(p, 7) == Speed::high && speed(p, 3) == Speed::unknown);
    p.speeds[0] |= 1u << 6;
    assert(speed(p, 7) == Speed::unknown);
    puts("PASS: xHCI port reset W1C policy, disconnect/overcurrent/timeout and protocol speed IDs");
}
