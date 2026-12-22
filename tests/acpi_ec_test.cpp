// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_ec.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
using namespace kernel::acpi;

struct Fake {
    uint8_t memory[256]{}, command = 0, address = 0, output = 0;
    uint64_t now = 0;
    bool obf = false, stuck = false, read_error = false;
    unsigned phase = 0, busy = 0, waits = 0;
    std::vector<unsigned> writes;

    EcTransport io() {
        return {this,
                [](void* p, bool status, uint8_t& v) {
                    auto& f = *static_cast<Fake*>(p);
                    if (f.read_error)
                        return false;
                    if (status) {
                        v = (f.obf ? 1 : 0) | ((f.stuck || f.busy) ? 2 : 0);
                        if (f.busy)
                            --f.busy;
                    } else {
                        assert(f.obf);
                        v = f.output;
                        f.obf = false;
                    }
                    return true;
                },
                [](void* p, bool command, uint8_t v) {
                    auto& f = *static_cast<Fake*>(p);
                    assert(!f.busy && !f.stuck);
                    f.writes.push_back((command ? 0x100 : 0) | v);
                    f.busy = 2;
                    if (command) {
                        assert(!f.obf);
                        f.command = v;
                        f.phase = 0;
                        if (v == 0x84) {
                            f.output = 0x42;
                            f.obf = true;
                        } else
                            assert(v == 0x80 || v == 0x81);
                    } else if (!f.phase++) {
                        f.address = v;
                        if (f.command == 0x80) {
                            f.output = f.memory[v];
                            f.obf = true;
                        }
                    } else {
                        assert(f.command == 0x81 && f.phase == 2);
                        f.memory[f.address] = v;
                    }
                    return true;
                },
                [](void* p) { return static_cast<Fake*>(p)->now; },
                [](void* p) {
                    auto& f = *static_cast<Fake*>(p);
                    f.now += 10000;
                    ++f.waits;
                }};
    }
};

int main() {
    Fake fake;
    EcProtocol ec;
    uint64_t value = 0x8877665544332211ull;
    assert(ec.transfer(fake.io(), 248, 8, true, value));
    assert(fake.memory[248] == 0x11 && fake.memory[255] == 0x88);
    value = 0;
    assert(ec.transfer(fake.io(), 248, 8, false, value) && value == 0x8877665544332211ull);
    assert(fake.waits && ec.healthy());
    const auto count = fake.writes.size();
    assert(!ec.transfer(fake.io(), 249, 8, false, value));
    assert(!ec.transfer(fake.io(), UINT64_MAX, 1, false, value));
    assert(!ec.transfer(fake.io(), 0, 0, false, value));
    assert(fake.writes.size() == count && ec.healthy());
    uint8_t query;
    assert(ec.query(fake.io(), query) && query == 0x42);
    Fake blocked;
    blocked.stuck = true;
    EcProtocol timeout;
    value = 123;
    assert(!timeout.transfer(blocked.io(), 0, 1, false, value));
    assert(!timeout.healthy() && value == 123 && blocked.now == 100000000);
    blocked.stuck = false;
    assert(!timeout.transfer(blocked.io(), 0, 1, true, value) && blocked.writes.empty());
    Fake stale;
    stale.obf = true;
    EcProtocol framing;
    assert(!framing.query(stale.io(), query) && !framing.healthy() && stale.writes.empty());
    Fake broken;
    broken.read_error = true;
    EcProtocol error;
    assert(!error.transfer(broken.io(), 0, 1, false, value) && !error.healthy());
    puts("PASS: EC byte sequencing, little-endian access, bounds, timeout and framing retention");
}
