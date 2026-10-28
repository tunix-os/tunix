#include <kernel/block.hpp>
#include <assert.h>
#include <stdio.h>
using namespace kernel::block;

int main() {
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
    Queue queue({1000, 512, 32, true, true});
    Ticket tickets[Queue::ordinary_capacity], active;
    Request next{};
    for (unsigned i = 0; i < Queue::ordinary_capacity; ++i)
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
    Queue reserved({1000, 512, 32, true, true});
    for (unsigned i = 0; i < Queue::ordinary_capacity; ++i)
        assert(reserved.submit({Operation::read, i, 1, 512}, tickets[i]));
    Ticket metadata, fence;
    assert(!reserved.submit({Operation::read, 0, 1, 512}, active));
    assert(reserved.submit({Operation::write, 100, 8, 4096, Service::writeback}, metadata));
    assert(reserved.submit({Operation::flush, 0, 0, 0, Service::writeback}, fence));
    assert(!reserved.submit({Operation::flush, 0, 0, 0, Service::writeback}, active));
    for (unsigned i = 0; i < Queue::ordinary_capacity; ++i) {
        assert(reserved.start(active, next) && active.slot == tickets[i].slot);
        assert(reserved.finish(active, Error::none)); // Hold completed normal slots.
    }
    assert(reserved.start(active, next) && active.slot == metadata.slot);
    assert(reserved.finish(active, Error::none) && reserved.release(active));
    assert(reserved.start(active, next) && next.operation == Operation::flush);
    assert(reserved.finish(active, Error::none) && reserved.release(active));
    assert(validate(disk, {Operation::read, 0, 2, 8192, Service::writeback}) == Error::invalid);
    puts("PASS: block bounds, cancellation, stale completion and retained uncertain DMA");
}
