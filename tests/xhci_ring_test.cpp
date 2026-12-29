// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_completion.hpp>
#include <kernel/usb/xhci_ring.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel::usb::xhci;

static void isochronous() {
    alignas(4096) Trb dma[IsoRing::entries]{};
    IsoRing iso;
    constexpr uint64_t base = 0x50000;
    assert(iso.initialize(dma, base));
    uint16_t sizes[IsoRing::capacity]{};
    for (auto& n : sizes)
        n = 196;
    assert(iso.issue(0x80000, 256, sizes, IsoRing::capacity, 196, true));
    assert(!iso.issue(0x80000, 256, sizes, 1, 196, false));
    assert(!(dma[0].control & 32) && (dma[0].control & 4));
    assert(dma[IsoRing::capacity - 1].control & 32);
    assert(!iso.complete(base + 7) && !iso.complete(base + sizeof(dma)));
    // Short input completion, followed by an IOC that retires preceding TDs.
    assert(iso.complete(base + 2 * 16) == 3);
    assert(!iso.complete(base + 2 * 16));
    assert(iso.complete(base + (IsoRing::capacity - 1) * 16) == IsoRing::capacity - 3);
    assert(!iso.pending());
    assert(iso.issue(0x80000, 256, sizes, 10, 196, false));
    assert((dma[IsoRing::entries - 1].control & 3) == 3 && !(dma[0].control & 1));
    assert(!iso.complete(base + (IsoRing::entries - 1) * 16));
    assert(iso.complete(base + 8 * 16) == 10);
}

int main() {
    isochronous();
    const kernel::usb::xhci::Trb disabled{0, 12u << 24, (32u << 10) | (3u << 16) | (1u << 24)};
    assert(kernel::usb::xhci::disabled_doorbell(disabled, true, 1, 3));
    assert(!kernel::usb::xhci::disabled_doorbell(disabled, false, 1, 3));
    assert(!kernel::usb::xhci::disabled_doorbell(disabled, true, 2, 3));
    assert(!kernel::usb::xhci::disabled_doorbell(disabled, true, 1, 4));
    auto stale = disabled;
    stale.parameter = 0x1230;
    assert(!kernel::usb::xhci::disabled_doorbell(stale, true, 1, 3));
    stale = disabled;
    stale.status = 1u << 24;
    assert(!kernel::usb::xhci::disabled_doorbell(stale, true, 1, 3));

    alignas(64) Trb commands[16]{}, events[16]{};
    CommandRing c;
    assert(!c.initialize(commands, 0xffc0, 16));
    assert(!c.initialize(commands, 0x1001, 16));
    assert(c.initialize(commands, 0x1000, 16));
    assert(!c.initialize(commands, 0x1000, 16));
    unsigned producer = 0;
    uint32_t cycle = 1;
    for (unsigned round = 0; round < 200; ++round) {
        uint64_t pointers[14];
        for (unsigned i = 0; i < 14; ++i) {
            assert(c.submit({round, i, 23u << 10}, pointers[i]));
            assert(pointers[i] == 0x1000 + producer * 16);
            assert(commands[producer].parameter == round);
            assert(commands[producer].status == i);
            assert((commands[producer].control & 1) == cycle);
            if (++producer == 15) {
                assert(commands[15].parameter == 0x1000);
                assert(commands[15].control == ((6u << 10) | 2 | cycle));
                producer = 0;
                cycle ^= 1;
            }
        }
        uint64_t refused = 42;
        assert(!c.submit({0, 0, 23u << 10}, refused) && !refused);
        assert(!c.complete(pointers[1]));
        assert(!c.complete(0x1001));
        for (auto pointer : pointers)
            assert(c.complete(pointer));
        assert(!c.complete(pointers[13]) && !c.pending());
    }
    uint64_t pointer;
    assert(!c.submit({0, 0, 6u << 10}, pointer));
    EventRing e;
    assert(e.initialize(events, 0x2000, 16));
    Trb value;
    assert(!e.pop(value));
    for (unsigned round = 0; round < 100; ++round) {
        for (unsigned i = 0; i < 16; ++i) {
            events[i] = {round, i, (33u << 10) | ((round + 1) & 1)};
            assert(e.pop(value));
            assert(value.parameter == round && value.status == i);
            assert(e.dequeue() == 0x2000 + ((i + 1) % 16) * 16);
        }
        assert(!e.pop(value));
    }
    alignas(64) Trb two_segments[512]{};
    EventRing dual;
    assert(!dual.initialize(two_segments, 0xfa00, 64, 2)); // Second segment crosses 64 KiB.
    assert(dual.initialize(two_segments, 0xf000, 256, 2));
    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < 512; ++i) {
            two_segments[i] = {round, i, (33u << 10) | ((round + 1) & 1)};
            assert(dual.pop(value) && value.parameter == round && value.status == i);
            const unsigned next = (i + 1) % 512;
            assert(dual.dequeue() == 0xf000 + next * sizeof(Trb));
            assert(dual.dequeue_segment() == next / 256);
        }
        assert(!dual.pop(value));
    }
    alignas(64) Trb transfer[16]{};
    TransferRing t;
    assert(t.initialize(transfer, 0x3000, 16));
    unsigned consumer = 0, transfer_cycle = 1;
    for (unsigned round = 0; round < 200; ++round) {
        Trb td[13]{};
        const unsigned count = round % 13 + 1;
        for (unsigned i = 0; i < count; ++i)
            td[i] = {round * 100 + i, i, (1u << 10) | (i + 1 < count ? 16u : 32u)};
        uint64_t terminal, ignored;
        assert(t.submit(td, count, terminal) && t.pending());
        assert(!t.submit(td, count, ignored));
        assert(!t.complete(0x4000) && t.pending());
        for (unsigned i = 0; i < count; ++i) {
            assert((transfer[consumer].control & 1) == transfer_cycle);
            assert(transfer[consumer].parameter == td[i].parameter);
            assert(t.owns(0x3000 + consumer * 16));
            assert(t.pointer(i) == 0x3000 + consumer * 16);
            assert(!t.owns(0x3000 + consumer * 16 + 1));
            if (i + 1 == count)
                assert(terminal == 0x3000 + consumer * 16);
            else
                assert(!t.complete(0x3000 + consumer * 16));
            if (++consumer == 15) {
                assert(transfer[consumer].parameter == 0x3000);
                assert((transfer[consumer].control & 1) == transfer_cycle);
                assert(transfer[consumer].control & 2);
                assert(!t.owns(0x3000 + consumer * 16));
                consumer = 0;
                transfer_cycle ^= 1;
            }
        }
        assert(t.complete(terminal) && !t.pending());
        assert(!t.complete(terminal) && !t.owns(terminal));
    }
    // The link and the empty slot are the only capacity reservations.
    alignas(64) Trb wider[64]{}, batch[63]{};
    TransferRing large;
    assert(large.initialize(wider, 0x4000, 64));
    for (auto& item : batch)
        item.control = 1u << 10;
    for (unsigned pass = 0; pass < 3; ++pass) {
        assert(!large.submit(batch, 63, pointer));
        assert(large.submit(batch, 62, pointer));
        assert(large.owns(large.pointer(0)) && large.pointer(61) == pointer);
        assert(large.complete(pointer));
    }
    // Replay the native N100 ordering: owned error completion arrives before
    // the worker observes port removal. Classification must retain the TD.
    Trb normal{0x6000, 64, (1u << 10) | (1u << 5)};
    uint64_t pending;
    assert(t.submit(&normal, 1, pending));
    Trb unplug{pending, (4u << 24) | 64, (3u << 24) | (3u << 16) | (32u << 10)};
    assert(disconnected_transfer(unplug, 3, 3, t.owns(unplug.parameter), 0x202a0));
    assert(t.pending()); // Observation is not completion or reuse permission.
    assert(!disconnected_transfer(unplug, 3, 3, true, 0x202a1));
    assert(!disconnected_transfer(unplug, 2, 3, true, 0x202a0));
    assert(!disconnected_transfer(unplug, 3, 5, true, 0x202a0));
    unplug.parameter += 1;
    assert(!disconnected_transfer(unplug, 3, 3, t.owns(unplug.parameter), 0x202a0));
    unplug.parameter = pending;
    unplug.control |= 4;
    assert(!disconnected_transfer(unplug, 3, 3, true, 0x202a0));
    assert(t.complete(pending));
    Trb forbidden{0, 0, 6u << 10};
    uint64_t refused;
    assert(!t.submit(&forbidden, 1, refused));
    puts("PASS: xHCI ring full/empty, cycle wrap, pointer correlation and event ownership");
}
