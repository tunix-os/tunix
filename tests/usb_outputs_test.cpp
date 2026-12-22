// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/outputs.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
using namespace kernel::usb::runtime;

int main() {
    Outputs queue;
    std::vector<Outputs::Slot> slots(257);
    uint8_t report[4097]{7};
    report[4096] = 143;
    for (auto& slot : slots) {
        slot.output.interface = {2, 3};
        slot.output.bytes = 1;
        slot.output.data = report;
        slot.output.route.controller = 70001;
    }
    uint64_t ticket;
    slots[0].output.bytes = sizeof(report);
    assert(!queue.submit(0, slots[0], ticket));
    assert(queue.submit(9, slots[0], ticket));
    Output running;
    assert(!queue.take(70000, running) && queue.take(70001, running));
    assert(running.ticket == ticket && running.bytes == sizeof(report) && running.data[0] == 7 &&
           running.data[4096] == 143);
    long result;
    assert(!queue.collect(9, ticket, result));
    assert(!queue.retire(9)); // Running orphan remains owned by the controller.
    for (unsigned i = 1; i < slots.size(); ++i) {
        uint64_t next;
        slots[i].output.route.controller = 2 + i % 2;
        assert(queue.submit(10, slots[i], next) && next > ticket);
    }
    Outputs::Slot* retired;
    assert(queue.complete(ticket, 0, retired) && retired == &slots[0]);
    assert(!queue.complete(ticket, 0, retired) && !retired);
    assert(queue.take(2, running) && running.ticket == slots[2].output.ticket);
    assert(queue.complete(running.ticket, -5, retired) && !retired);
    assert(!queue.collect(12, running.ticket, result));
    assert(queue.collect(10, running.ticket, result) == &slots[2] && result == -5);
    queue.withdraw({2, 2}, -19);
    assert(!queue.collect(10, slots[1].output.ticket, result));
    queue.withdraw({2, 3}, -19);
    assert(queue.collect(10, slots[1].output.ticket, result) == &slots[1] && result == -19);
    unsigned count = 0;
    for (auto* p = queue.retire(10); p; p = p->retired_next)
        ++count;
    assert(count == slots.size() - 3 && !queue.take(3, running));
    puts("PASS: USB output growth, controller FIFO, generation, owner and orphan retirement");
}
