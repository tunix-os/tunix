// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_allocation_io.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace kernel::pci;

struct Fixture {
    uint8_t bytes[2][256]{};
    unsigned writes = 0, fail = 0;

    Fixture() {
        set(0, 0, 4, 0x000c1b36);
        set(0, 0x0e, 1, 1);
        set(0, 0x24, 4, 0x10001); // 64-bit prefetch forwarding supported.
        set(1, 0, 4, 0x11e81234);
        set(1, 0x18, 4, 0xc); // BAR2: 64-bit, prefetchable.
        set(1, 0x20, 4, 1);   // BAR4: IO.
    }

    void set(unsigned bus, unsigned offset, unsigned width, uint32_t value) {
        for (unsigned i = 0; i < width; ++i)
            bytes[bus][offset + i] = value >> (i * 8);
    }

    uint32_t get(unsigned bus, unsigned offset, unsigned width) const {
        uint32_t result = 0;
        for (unsigned i = 0; i < width; ++i)
            result |= uint32_t(bytes[bus][offset + i]) << (i * 8);
        return result;
    }

    static bool read(void* context, Address a, uint16_t offset, unsigned width, uint32_t& value) {
        auto& f = *static_cast<Fixture*>(context);
        if (a.segment != 1 || a.bus > 1 || a.function || a.device != (a.bus ? 0 : 3) ||
            offset + width > 256 || (a.bus && f.get(0, 0x18, 4) != 0x10100))
            return false;
        value = f.get(a.bus, offset, width);
        return true;
    }

    static bool write(void* context, Address a, uint16_t offset, unsigned width, uint32_t value) {
        auto& f = *static_cast<Fixture*>(context);
        ++f.writes;
        if (f.writes != f.fail)
            f.set(a.bus, offset, width, value);
        return true; // Failed publication is detected by readback, not transport status.
    }

    ConfigWriter transport() {
        return {{this, read, 256}, write};
    }
};

int main() {
    AllocationNode nodes[2]{};
    nodes[0].device = 3;
    nodes[0].bridge = true;
    nodes[1].parent = 0;
    nodes[1].count = 3;
    nodes[1].bars[0] = {0x100000, 0, AllocationSpace::memory, false};
    nodes[1].bars[1] = {0x200000000, 2, AllocationSpace::prefetch, true};
    nodes[1].bars[2] = {32, 4, AllocationSpace::io, false};
    const AllocationAperture apertures[]{{{0x40000000, 0x50000000}, AllocationSpace::memory},
                                         {{0x200000000, 0x800000000}, AllocationSpace::prefetch},
                                         {{0x1000, 0x10000}, AllocationSpace::io}};
    const AllocationIdentity ids[]{{0x000c1b36, 1}, {0x11e81234, 0}};
    AllocationPlan plan;
    assert(plan_allocation(1, 0, 1, 15, nodes, 2, apertures, 3, nullptr, 0, plan));
    Fixture good;
    AllocationState state{};
    assert(program_allocation(good.transport(), nodes, ids, plan, state));
    assert(state == AllocationState::configured && good.get(0, 4, 2) == 3 &&
           good.get(1, 4, 2) == 3);
    assert(good.get(0, 0x28, 4) == 2 && good.get(0, 0x2c, 4) == 3);
    assert(good.get(1, 0x1c, 4) == 2 && good.get(1, 0x18, 4) == 0xc);
    // Every changed register must be read back; a lost write leaves published
    // state and cannot be retried through this API as a fresh transaction.
    unsigned failures = 0;
    for (unsigned fail = 1; fail <= good.writes; ++fail) {
        Fixture f;
        f.fail = fail;
        state = AllocationState::untouched;
        if (!program_allocation(f.transport(), nodes, ids, plan, state)) {
            ++failures;
            assert(state == AllocationState::published && f.writes == fail);
            assert(!program_allocation(f.transport(), nodes, ids, plan, state) && f.writes == fail);
        }
        // Writing an already-equal field is intentionally indistinguishable.
    }
    assert(failures >= 8);
    Fixture f;
    f.set(0, 4, 2, 4);
    state = AllocationState::untouched;
    assert(!program_allocation(f.transport(), nodes, ids, plan, state) && !f.writes &&
           state == AllocationState::untouched);
    f = Fixture{};
    nodes[1].bars[0].index = 6;
    assert(!program_allocation(f.transport(), nodes, ids, plan, state) && !f.writes);
    nodes[1].bars[0].index = 0;
    plan.nodes[1].bars[0] = {0x60000000, 0x60100000};
    assert(!program_allocation(f.transport(), nodes, ids, plan, state) && !f.writes);
    puts("PCI allocation programming/readback, high BARs, refusal and retained uncertainty passed");
}
