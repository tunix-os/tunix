#include <kernel/usb/outputs.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel::usb::runtime;

int main() {
    Outputs queue;
    Output request;
    request.interface = {2, 3};
    request.bytes = 1;
    request.data[0] = 7;
    uint64_t ticket, second;
    assert(!queue.submit(0, request, ticket));
    assert(queue.submit(9, request, ticket));
    Output running;
    assert(!queue.take(3, 4, running) && queue.take(0, 3, running));
    assert(running.ticket == ticket && running.data[0] == 7);
    long result;
    assert(!queue.collect(9, ticket, result));
    queue.retire(9);
    for (unsigned i = 0; i < 15; ++i)
        assert(queue.submit(10, request, second));
    assert(!queue.submit(10, request, second)); // Running orphan still holds its slot.
    assert(queue.complete(ticket, 0) && !queue.collect(9, ticket, result));
    assert(queue.submit(10, request, second) && second > ticket);
    queue.withdraw({2, 2}, -19);
    assert(!queue.collect(10, second, result));
    queue.withdraw({2, 3}, -19);
    assert(queue.collect(10, second, result) && result == -19);
    assert(!queue.collect(10, second, result));
    queue.retire(10);
    assert(queue.submit(11, request, ticket) && queue.take(0, 3, running));
    assert(queue.complete(ticket, -5) && !queue.complete(ticket, 0));
    assert(!queue.collect(12, ticket, result));
    assert(queue.collect(11, ticket, result) && result == -5);
    puts(
        "PASS: USB output generations, owner isolation, queue bounds and running-orphan retention");
}
