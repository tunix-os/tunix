// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_device.hpp>
#include <assert.h>
#include <stdio.h>
using namespace kernel::block;

struct Backend {
    InlineQueue queue{{8, 512, 2, true, true}};
    unsigned calls = 0;
    uint64_t progress = 0;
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
        [](void* p, Ticket t) { return static_cast<Backend*>(p)->queue.release(t); },
        [](void* p, Ticket t, Lifecycle::State& state, Error& error) {
            return static_cast<Backend*>(p)->queue.inspect(t, state, error) ? Error::none
                                                                            : Error::invalid;
        },
        [](void* p) { return static_cast<Backend*>(p)->progress; },
        [](void* p, uint64_t sequence, uint64_t deadline) {
            assert(deadline == 123);
            return static_cast<Backend*>(p)->progress != sequence;
        }};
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
    assert(select({Transport::ahci, 5}) == disk);
    assert(!select({Transport::nvme, 5}));
    assert(select({Transport::ahci, 5, true, 2, 0, 3, 0}) == disk);
    assert(!select({Transport::ahci, 5, true, 1, 0, 3, 0}));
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
    Io held[InlineQueue::ordinary_capacity];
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

    // A failed suffix leaves its output untouched; accepted entries retain their
    // media charges until explicit release, including after cancellation.
    Submission batch[] = {{{Operation::read, 0, 1, 512}},
                          {{Operation::read, 8, 1, 512}},
                          {{Operation::read, 1, 1, 512}}};
    Io batch_io[3]{};
    auto admitted = submit_batch(*disk, batch, batch_io, 3);
    assert(admitted.accepted == 1 && admitted.error == Error::range);
    assert(!batch_io[1].device && !batch_io[2].device);
    Lifecycle::State polled = Lifecycle::State::idle;
    Error result = Error::io;
    assert(poll(batch_io[0], polled, result) == Error::none);
    assert(polled == Lifecycle::State::queued);
    uint64_t sequence = UINT64_MAX;
    bool changed = true;
    assert(observe(*disk, sequence) == Error::none && sequence == 0);
    assert(wait_activity(*disk, sequence, 123, changed) == Error::none && !changed);
    assert(cancel(batch_io[0]));
    ++backend.progress; // A completion between scan and park cannot be lost.
    assert(wait_activity(*disk, sequence, 123, changed) == Error::none && changed);
    assert(poll(batch_io[0], polled, result) == Error::none);
    assert(polled == Lifecycle::State::complete && result == Error::cancelled);
    assert(release(batch_io[0]));
    assert(poll(batch_io[0], polled, result) == Error::invalid);
    assert(polled == Lifecycle::State::complete && result == Error::cancelled);
    assert(submit_batch(*disk, nullptr, nullptr, 0).error == Error::none);
    assert(submit_batch(*disk, batch, batch_io, max_batch + 1).accepted == 0);
    batch[1].request.lba = 1;
    admitted = submit_batch(*disk, batch, batch_io, 3);
    assert(admitted.accepted == 3 && admitted.error == Error::none);
    for (auto pending : batch_io)
        assert(cancel(pending) && release(pending));

    // Quarantined active writes cannot become a read-only filesystem snapshot.
    assert(submit(*disk, {Operation::write, 0, 1, 512}, source, io) == Error::none);
    assert(backend.queue.start(ticket, request) && backend.queue.quarantine(ticket));
    assert(!release(io) && !acquire_read(*disk));
    Device forged = *disk;
    assert(submit(forged, {Operation::flush, 0, 0, 0}, nullptr, io) == Error::invalid);
    assert(register_device(disk->geometry, &backend, operations, disk->metadata));
    assert(!select({Transport::ahci, 5})); // Duplicate matches cannot silently retarget.
    for (unsigned i = 2; i < 65; ++i)
        assert(register_device(disk->geometry, &backend, operations));
    assert(device(0) == disk && device(64)->index == 64 && !device(65));
    puts("PASS: block backend admission, error propagation, cancellation and stale handles");
}
