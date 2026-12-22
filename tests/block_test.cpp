// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block.hpp>
#include <assert.h>
#include <stdio.h>
#include <initializer_list>
using namespace kernel::block;

static void weighted_dispatch() {
    Geometry disk{4096, 512, 32, true, true, WritePersistence::fua};
    Queue::Slot initial[24], expanded[256];
    Queue queue(disk, 2, initial, 24);
    Ticket active;
    Request next{};
    auto post = [&](Operation op, uint64_t at, uint16_t weight, unsigned count = 1,
                    Service service = Service::ordinary, bool fua = false) {
        Ticket pending;
        assert(queue.submit({op, at, count, count * 512ul, service, fua, weight, weight}, pending));
        return pending;
    };
    auto complete = [&](Ticket expected) {
        assert(queue.start(active, next) && active.slot == expected.slot &&
               active.generation == expected.generation);
        assert(queue.finish(active, Error::none) && queue.release(active));
    };
    for (auto direction : {Operation::read, Operation::write}) {
        Ticket normal[9], high[9];
        for (unsigned i = 0; i < 9; ++i) {
            normal[i] = post(direction, 2 * i, 100);
            high[i] = post(direction, 2 * i + 1, 300);
        }
        complete(high[0]);
        if (direction == Operation::read)
            assert(queue.grow(expanded, 256)); // Live tags survive relocation.
        complete(high[1]);
        complete(normal[0]);
        complete(high[2]);
        complete(high[3]);
        complete(high[4]);
        complete(normal[1]);
        complete(high[5]);
        assert(queue.cancel(high[6]) && queue.release(high[6]));
        for (unsigned i = 0; i < 9; ++i) {
            assert(queue.start(active, next));
            assert(queue.finish(active, Error::none) && queue.release(active));
        }
    }

    // A large request pays for all its sectors. Overlapping writes, direction
    // changes, flushes, FUA and reserved credit separate dispatch cohorts.
    auto small = post(Operation::read, 1, 100);
    auto large = post(Operation::read, 2, 300, 4);
    auto a = post(Operation::write, 9, 10, 4);
    auto b = post(Operation::write, 12, 10000);
    auto fence = post(Operation::flush, 0, 100, 0);
    auto c = post(Operation::write, 8, 1, 1, Service::ordinary, true);
    auto d = post(Operation::write, 10, 100, 1, Service::writeback);
    auto e = post(Operation::write, 11, 10000);
    for (auto t : {small, large, a, b, fence, c, d, e})
        complete(t);

    auto head = post(Operation::read, 1, 10);
    auto fast = post(Operation::read, 2, 10000);
    assert(queue.start(
        active, next, [](void* p, Ticket t) { return t.slot == static_cast<Ticket*>(p)->slot; },
        &head));
    assert(active.slot == head.slot);
    assert(queue.finish(active, Error::none) && queue.release(active));
    complete(fast);
    // Default-weight queues remain FIFO after the weighted traffic drains.
    a = post(Operation::read, 1, 100, 8);
    b = post(Operation::read, 12, 100);
    complete(a);
    complete(b);
    assert(!queue.submit({Operation::read, 0, 1, 512, Service::ordinary, false, 0}, active));
}

int main() {
    weighted_dispatch();
    Geometry disk{100, 512, 32, true, true};
    assert(validate(disk, {Operation::read, 99, 1, 512}) == Error::none);
    assert(validate(disk, {Operation::read, 99, 2, 1024}) == Error::range);
    assert(validate(disk, {Operation::read, UINT64_MAX, 1, 512}) == Error::range);
    assert(validate(disk, {Operation::read, 0, 0, 0}) == Error::invalid);
    assert(validate(disk, {Operation::write, 0, 33, 33 * 512}) == Error::invalid);
    assert(validate(disk, {Operation::read, 0, 2, 512}) == Error::invalid);
    assert(validate(disk, {Operation(255), 0, 1, 512}) == Error::invalid);
    assert(validate(disk, {Operation::flush, 0, 0, 0}) == Error::none);
    assert(validate(disk, {Operation::flush, 1, 0, 0}) == Error::invalid);
    disk.writable = false;
    assert(validate(disk, {Operation::write, 0, 1, 512}) == Error::read_only);
    disk.flush = false;
    assert(validate(disk, {Operation::flush, 0, 0, 0}) == Error::unsupported);
    disk.sector_bytes = 4096;
    assert(validate(disk, {Operation::read, 0, 1, 4096}) == Error::none);

    Geometry large{4096, 512, 128, true, true};
    assert(validate(large, {Operation::write, 0, 128, 65536, Service::writeback}) == Error::none);
    large.max_sectors = 256;
    assert(validate(large, {Operation::write, 0, 129, 66048, Service::writeback}) ==
           Error::invalid);
    large.max_sectors = 8;
    assert(validate(large, {Operation::write, 0, 128, 65536, Service::writeback}) ==
           Error::invalid);

    Lifecycle request;
    uint64_t previous = 0;
    for (unsigned i = 0; i < 1000; ++i) {
        uint64_t token = 0, unchanged = 42;
        assert(request.enqueue(token) && token > previous);
        assert(!request.enqueue(unchanged) && unchanged == 42);
        assert(!request.publish(previous) && !request.release(token));
        if (i % 3 == 0) {
            assert(request.cancel(token));
            assert(!request.publish(token));
            assert(request.result() == Error::cancelled);
        } else {
            assert(request.publish(token));
            assert(!request.cancel(token) && !request.release(token));
            if (i % 3 == 1) {
                assert(request.quarantine(token));
                assert(!request.release(token));
                assert(!request.finish(token, Error::none));
                assert(request.retire(token));
                assert(request.result() == Error::uncertain);
            } else {
                assert(!request.finish(token, Error::cancelled));
                assert(request.finish(token, Error::io));
                assert(request.result() == Error::io);
            }
        }
        assert(request.release(token));
        assert(!request.release(token) && !request.finish(token, Error::none));
        previous = token;
    }
    InlineQueue queue({1000, 512, 32, true, true});
    Ticket tickets[InlineQueue::ordinary_capacity], active;
    Request next{};
    for (unsigned i = 0; i < InlineQueue::ordinary_capacity; ++i)
        assert(queue.submit(i == 1 ? Request{Operation::flush, 0, 0, 0}
                                   : Request{Operation::write, i, 1, 512},
                            tickets[i]));
    assert(!queue.submit({Operation::read, 0, 1, 512}, active));
    assert(queue.start(active, next) && active.slot == tickets[0].slot);
    assert(!queue.start(active, next) && !queue.cancel(tickets[0]));
    assert(!queue.release(tickets[0]));
    assert(queue.finish(tickets[0], Error::none));
    assert(queue.start(active, next) && next.operation == Operation::flush);
    assert(!queue.start(active, next));
    assert(queue.finish(tickets[1], Error::none));
    assert(queue.release(tickets[0]));
    Ticket reused;
    assert(queue.submit({Operation::write, 40, 1, 512}, reused));
    assert(reused.slot == tickets[0].slot && reused.generation != tickets[0].generation);
    assert(!queue.cancel(tickets[0]));
    // Slot reuse must not allow new work to jump ahead of older queued work.
    assert(queue.start(active, next) && next.lba == 2);
    assert(queue.quarantine(active));
    assert(!queue.release(active) && !queue.finish(active, Error::none));
    assert(queue.retire(active));
    Lifecycle::State state;
    Error result;
    assert(queue.inspect(active, state, result) && result == Error::uncertain);
    assert(queue.release(active));
    assert(!queue.start(active, next));
    assert(!queue.submit({Operation::read, 0, 1, 512}, active));
    assert(queue.cancel(reused) && queue.release(reused));
    InlineQueue reserved({1000, 512, 32, true, true});
    for (unsigned i = 0; i < InlineQueue::ordinary_capacity; ++i)
        assert(reserved.submit({Operation::read, i, 1, 512}, tickets[i]));
    Ticket metadata, fence;
    assert(!reserved.submit({Operation::read, 0, 1, 512}, active));
    assert(reserved.submit({Operation::write, 100, 8, 4096, Service::writeback}, metadata));
    assert(reserved.submit({Operation::flush, 0, 0, 0, Service::writeback}, fence));
    assert(!reserved.submit({Operation::flush, 0, 0, 0, Service::writeback}, active));
    for (unsigned i = 0; i < InlineQueue::ordinary_capacity; ++i) {
        assert(reserved.start(active, next) && active.slot == tickets[i].slot);
        assert(reserved.finish(active, Error::none)); // Hold completed normal slots.
    }
    assert(reserved.start(active, next) && active.slot == metadata.slot);
    assert(reserved.finish(active, Error::none) && reserved.release(active));
    assert(reserved.start(active, next) && next.operation == Operation::flush);
    assert(reserved.finish(active, Error::none) && reserved.release(active));
    assert(validate(disk, {Operation::read, 0, 17, 69632, Service::writeback}) == Error::invalid);
    InlineQueue concurrent({1000, 512, 32, true, true}, 3);
    Ticket first, second, third, barrier, after;
    assert(concurrent.submit({Operation::write, 0, 1, 512}, first));
    assert(concurrent.submit({Operation::write, 1, 1, 512}, second));
    assert(concurrent.submit({Operation::read, 2, 1, 512}, third));
    assert(concurrent.submit({Operation::flush, 0, 0, 0}, barrier));
    assert(concurrent.submit({Operation::write, 3, 1, 512}, after));
    for (unsigned i = 0; i < 3; ++i)
        assert(concurrent.start(active, next) && next.lba == i);
    assert(!concurrent.start(active, next));
    // Out-of-order success and failure both retire commands, but the barrier
    // cannot pass while even one predecessor is still active.
    assert(concurrent.finish(second, Error::io));
    assert(!concurrent.start(active, next));
    assert(concurrent.finish(third, Error::none));
    assert(!concurrent.start(active, next));
    assert(concurrent.finish(first, Error::none));
    assert(concurrent.start(active, next) && active.slot == barrier.slot);
    assert(!concurrent.start(active, next));
    assert(concurrent.finish(barrier, Error::none));
    assert(concurrent.start(active, next) && active.slot == after.slot);
    assert(concurrent.quarantine(after));
    assert(!concurrent.start(active, next) && !concurrent.release(after));
    for (auto done : {first, second, third, barrier})
        assert(concurrent.release(done));
    Queue::Slot slots[259];
    Queue deep(disk, 257, slots, 259);
    Ticket many[257];
    const Request read{Operation::read, 0, 1, 4096};
    for (auto& t : many)
        assert(deep.submit(read, t));
    assert(!deep.submit(read, active));
    assert(deep.cancel(many[129]) && deep.release(many[129]));
    Ticket recycled;
    assert(deep.submit(read, recycled) && recycled.slot == many[129].slot);
    assert(!deep.cancel(many[129]));
    for (unsigned i = 0; i < 257; ++i)
        if (i != 129)
            assert(deep.start(active, next) && active.slot == many[i].slot);
    assert(deep.start(active, next) && active.generation == recycled.generation);

    // Relocate a full ledger with both a queued writeback and an active read.
    Queue::Slot small[4], bigger[10];
    Queue growing(disk, 1, small, 4);
    Ticket old, queued, prepaid, extra;
    assert(growing.submit(read, old) && growing.submit(read, queued));
    assert(growing.start(active, next) && active.slot == old.slot);
    assert(growing.needs_ordinary_slot());
    assert(growing.submit({Operation::read, 0, 1, 4096, Service::writeback}, prepaid));
    assert(growing.grow(bigger, 10) && !growing.needs_ordinary_slot());
    assert(growing.reserved(prepaid.slot) && growing.reserve_index(prepaid.slot) == 0);
    assert(growing.submit(read, extra) && extra.slot == 4 && !growing.reserved(extra.slot));
    assert(growing.cancel(queued) && growing.release(queued));
    assert(growing.finish(old, Error::none) && growing.release(old));
    assert(growing.start(active, next) && active.slot == prepaid.slot);
    assert(growing.finish(prepaid, Error::none) && growing.release(prepaid));
    assert(growing.start(active, next) && active.slot == extra.slot);
    assert(growing.finish(extra, Error::none) && growing.release(extra));
    growing.detach_storage();
    assert(!growing.submit(read, extra) && !growing.release(old));

    InlineQueue zero_depth(disk, 0), excessive_depth(disk, InlineQueue::capacity + 1);
    assert(!zero_depth.submit({Operation::read, 0, 1, 4096}, active));
    assert(!excessive_depth.submit({Operation::read, 0, 1, 4096}, active));
    puts("PASS: block bounds, cancellation, stale completion and retained uncertain DMA");
}
