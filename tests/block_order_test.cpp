#include <kernel/block_order.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel::block;

int main() {
    Order order;
    Order::Stamp a, b, fence, later, next;
    assert(order.submit(Operation::write, a));
    assert(order.submit(Operation::read, b));
    assert(order.submit(Operation::flush, fence));
    assert(!order.submit(Operation::flush, next));
    assert(order.submit(Operation::write, later));
    assert(order.runnable(a) && order.runnable(b));
    assert(!order.runnable(fence) && !order.runnable(later));
    assert(!order.finish(fence));
    assert(order.finish(b) && !order.finish(b));
    assert(!order.runnable(fence));
    assert(order.finish(a) && order.runnable(fence));
    assert(!order.runnable(later));
    assert(order.finish(fence) && order.runnable(later));
    assert(order.finish(later));
    for (unsigned i = 0; i < 1000; ++i) {
        assert(order.submit(Operation::write, a));
        assert(order.submit(Operation::flush, fence));
        assert(order.submit(Operation::read, b));
        assert(order.finish(fence, true));
        // Cancelling a queued fence does not mix two unfinished epoch banks.
        assert(!order.runnable(b) && !order.can_submit(Operation::flush));
        assert(order.finish(a, true));
        assert(order.runnable(b));
        assert(order.submit(Operation::flush, next));
        assert(!order.runnable(next));
        assert(order.finish(b));
        assert(order.runnable(next) && order.finish(next));
    }
    assert(order.submit(Operation::flush, fence));
    assert(order.finish(fence, true));
    assert(order.can_submit(Operation::flush));
    Geometry geometry{1024, 512, 512, true, true};
    InlineQueue lanes[2]{InlineQueue{geometry, 8}, InlineQueue{geometry, 8}};
    Order cross;
    Order::Stamp stamps[2][InlineQueue::capacity]{};
    Ticket before, barrier, after, selected;
    Request request;
    assert(lanes[0].submit({Operation::write, 0, 1, 512}, before));
    assert(cross.submit(Operation::write, stamps[0][before.slot]));
    assert(lanes[1].submit({Operation::flush, 0, 0, 0}, barrier));
    assert(cross.submit(Operation::flush, stamps[1][barrier.slot]));
    assert(lanes[0].submit({Operation::read, 0, 1, 512}, after));
    assert(cross.submit(Operation::read, stamps[0][after.slot]));

    struct Admission {
        Order& order;
        Order::Stamp* stamps;
    } admissions[]{{cross, stamps[0]}, {cross, stamps[1]}};

    auto allowed = [](void* p, Ticket ticket) {
        auto& a = *static_cast<Admission*>(p);
        return a.order.runnable(a.stamps[ticket.slot]);
    };
    assert(lanes[0].start(selected, request, allowed, &admissions[0]) &&
           selected.slot == before.slot);
    assert(!lanes[0].start(selected, request, allowed, &admissions[0]));
    assert(!lanes[1].start(selected, request, allowed, &admissions[1]));
    assert(lanes[0].finish(before, Error::none));
    assert(cross.finish(stamps[0][before.slot]));
    assert(lanes[1].start(selected, request, allowed, &admissions[1]));
    assert(!lanes[0].start(selected, request, allowed, &admissions[0]));
    assert(lanes[1].finish(barrier, Error::none));
    assert(cross.finish(stamps[1][barrier.slot]));
    assert(lanes[0].start(selected, request, allowed, &admissions[0]) &&
           selected.slot == after.slot);
    assert(lanes[0].finish(after, Error::none) && cross.finish(stamps[0][after.slot]));
    assert(lanes[0].release(before) && lanes[0].release(after) && lanes[1].release(barrier));
    puts(
        "PASS: cross-lane fence epochs, reversed completion, queued cancellation and repeated barriers");
}
