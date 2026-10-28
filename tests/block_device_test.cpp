#include <kernel/block_device.hpp>
#include <assert.h>
#include <stdio.h>
using namespace kernel::block;

struct Backend {
    Queue queue{{8, 512, 2, true, true}};
    unsigned calls = 0;
};

int main() {
    Backend backend;
    const Operations operations{
        [](void* p, const Request& r, const void*, Ticket& ticket) {
            auto& b = *static_cast<Backend*>(p);
            ++b.calls;
            return b.queue.submit(r, ticket) ? Error::none : Error::busy;
        },
        [](void* p, Ticket t) { return static_cast<Backend*>(p)->queue.cancel(t); },
        [](void* p, Ticket t, void*, size_t) {
            Lifecycle::State state;
            Error error;
            if (!static_cast<Backend*>(p)->queue.inspect(t, state, error))
                return Error::invalid;
            return state == Lifecycle::State::complete ? error : Error::busy;
        },
        [](void* p, Ticket t) { return static_cast<Backend*>(p)->queue.release(t); }};
    assert(!register_device({8, 512, 2, true, true}, &backend, {}));
    const auto* disk = register_device({8, 512, 2, true, true}, &backend, operations);
    assert(disk && device_count() == 1 && device(0) == disk && !device(1));
    Io io;
    assert(submit(*disk, {Operation::read, 8, 1, 512}, nullptr, io) == Error::range);
    assert(submit(*disk, {Operation::write, 0, 1, 512}, nullptr, io) == Error::invalid);
    assert(!backend.calls && !io.device);
    assert(submit(*disk, {Operation::read, 7, 1, 512}, nullptr, io) == Error::none);
    const auto stale = io;
    assert(!release(io) && cancel(io));
    assert(wait(io) == Error::cancelled && release(io));
    assert(submit(*disk, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::none);
    assert(!cancel(stale) && wait(stale) == Error::invalid && !release(stale));
    Request request;
    Ticket ticket;
    assert(backend.queue.start(ticket, request) && request.operation == Operation::flush);
    assert(!cancel(io));
    assert(backend.queue.finish(ticket, Error::io));
    assert(wait(io) == Error::io && release(io));
    Device forged = *disk;
    assert(submit(forged, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::invalid);
    for (unsigned i = 1; i < 16; ++i)
        assert(register_device(disk->geometry, &backend, operations));
    assert(!register_device(disk->geometry, &backend, operations));
    puts("PASS: block backend admission, error propagation, cancellation and stale handles");
}
