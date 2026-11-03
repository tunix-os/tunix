#include <kernel/block_device.hpp>
#include <assert.h>
#include <stdio.h>
using namespace kernel::block;

struct Backend {
    Queue queue{{8, 512, 2, true, true}};
    unsigned calls = 0;
    const Device* disk = nullptr;
};

int main() {
    Backend backend;
    const Operations operations{
        [](void* p, const Request& r, const void*, Ticket& ticket) {
            auto& b = *static_cast<Backend*>(p);
            ++b.calls;
            if (r.operation != Operation::read)
                assert(!acquire_read(*b.disk)); // Charge precedes even backend entry.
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
    Metadata metadata{};
    metadata.transport = Transport::ahci;
    metadata.pci_valid = true;
    metadata.slot = 32;
    assert(!register_device({8, 512, 2, true, true}, &backend, operations, metadata));
    metadata.slot = 3;
    metadata.segment = 2;
    metadata.unit = 5;
    for (auto& ch : metadata.model)
        ch = 'M'; // Producer has no terminator: registry still bounds publication.
    metadata.serial[0] = '\x1b';
    const auto* disk = register_device({8, 512, 2, true, true}, &backend, operations, metadata);
    assert(disk && disk->metadata.model[40] == 0 && disk->metadata.serial[0] == '?');
    assert(disk->metadata.segment == 2 && disk->metadata.unit == 5);
    metadata.model[0] = 'X';
    assert(disk->metadata.model[0] == 'M'); // Immutable copied state, no borrowed storage.
    backend.disk = disk;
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
    // The charge starts before backend submission and outlives completion.
    assert(submit(*disk, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::none);
    assert(!acquire_read(*disk));
    assert(backend.queue.start(ticket, request) && backend.queue.finish(ticket, Error::none));
    assert(!acquire_read(*disk));
    const auto completed = io;
    assert(release(io) && !release(completed));
    assert(acquire_read(*disk) && acquire_read(*disk));
    const auto calls = backend.calls;
    assert(submit(*disk, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::busy);
    unsigned char source[512]{};
    assert(submit(*disk, {Operation::write, 0, 1, 512}, source, io) == Error::busy);
    assert(backend.calls == calls); // Refusal happens before any backend call.
    assert(release_read(*disk));
    assert(submit(*disk, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::busy);
    assert(release_read(*disk) && !release_read(*disk));
    assert(submit(*disk, {Operation::write, 0, 1, 512}, source, io) == Error::none);
    assert(cancel(io) && !acquire_read(*disk));
    assert(release(io) && acquire_read(*disk) && release_read(*disk));

    // Backend exhaustion must roll back every unpublished mutation charge.
    Io held[Queue::ordinary_capacity];
    for (auto& pending : held)
        assert(submit(*disk, {Operation::read, 0, 1, 512}, nullptr, pending) == Error::none);
    assert(submit(*disk, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::busy);
    assert(acquire_read(*disk));
    for (auto pending : held)
        assert(cancel(pending) && release(pending));
    assert(release_read(*disk));

    WriteOwner owner, other;
    assert(acquire_write(*disk, owner) && owner.epoch());
    assert(!acquire_write(*disk, other) && !acquire_read(*disk));
    assert(submit(*disk, {Operation::read, 0, 1, 512}, nullptr, io) == Error::busy);
    assert(submit(*disk, {Operation::write, 0, 1, 512}, source, io) == Error::busy);
    assert(submit(*disk, {Operation::read, 0, 1, 512}, nullptr, io, &owner) == Error::none);
    assert(!release_write(owner) && cancel(io) && !release_write(owner));
    assert(release(io) && release_write(owner) && !owner.epoch());
    assert(submit(*disk, {Operation::read, 0, 1, 512}, nullptr, io, &owner) == Error::invalid);
    assert(submit(*disk, {Operation::read, 0, 1, 512}, nullptr, io) == Error::none);
    assert(!acquire_write(*disk, owner) && cancel(io) && !acquire_write(*disk, owner));
    assert(release(io) && acquire_write(*disk, owner));
    assert(submit(*disk, {Operation::write, 0, 1, 512}, source, io, &owner) == Error::none);
    assert(backend.queue.start(ticket, request) && backend.queue.finish(ticket, Error::none));
    assert(!release_write(owner) && release(io) && release_write(owner));

    // Quarantined active writes cannot become a read-only filesystem snapshot.
    assert(submit(*disk, {Operation::write, 0, 1, 512}, source, io) == Error::none);
    assert(backend.queue.start(ticket, request) && backend.queue.quarantine(ticket));
    assert(!release(io) && !acquire_read(*disk));
    Device forged = *disk;
    assert(submit(forged, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::invalid);
    for (unsigned i = 1; i < 16; ++i)
        assert(register_device(disk->geometry, &backend, operations));
    assert(!register_device(disk->geometry, &backend, operations));
    puts("PASS: block backend admission, error propagation, cancellation and stale handles");
}
