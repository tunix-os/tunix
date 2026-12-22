// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_device.hpp>
#include <kernel/block_range.hpp>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <vector>
using namespace kernel::block;

namespace kernel::memory {
extern bool refuse_allocations;
}

struct Backend {
    struct Slot {
        Request request{};
        uint64_t generation = 0;
        bool live = false, ready = false;
        unsigned char bytes[4096]{};
    } slots[13];

    unsigned char disk[32 * 8192]{};
    unsigned submitted = 0, retired = 0, active = 0, peak = 0, reserved = 0;
    uint64_t sequence = 0;
    bool refuse_ordinary = false, fail = false, uncertain = false, discard = false;
};

int main() {
    Backend b;
    Operations ops{[](void* p, const Request& request, const void* data, Ticket& ticket) {
                       auto& b = *static_cast<Backend*>(p);
                       if (b.refuse_ordinary && request.service == Service::ordinary)
                           return Error::no_memory;
                       for (unsigned i = 0; i < 13; ++i) {
                           auto& s = b.slots[i];
                           if (s.live)
                               continue;
                           s.request = request;
                           s.generation = ++b.submitted;
                           s.live = true;
                           s.ready = false;
                           if (data)
                               std::memcpy(s.bytes, data, request.bytes);
                           ticket = {i, s.generation};
                           ++b.active;
                           if (b.active > b.peak)
                               b.peak = b.active;
                           b.reserved += request.service == Service::writeback;
                           return Error::none;
                       }
                       return Error::busy;
                   },
                   [](void*, Ticket) { return false; },
                   [](void* p, Ticket ticket, void* data, size_t capacity) {
                       auto& b = *static_cast<Backend*>(p);
                       auto& s = b.slots[ticket.slot];
                       assert(s.live && s.generation == ticket.generation && s.ready);
                       // Keep the first request unfinished while later completions refill
                       // the window. Waiting for the whole first batch fails this check.
                       if (ticket.generation == 1 && !b.refuse_ordinary && !b.fail && !b.discard)
                           assert(b.submitted == 32);
                       if (b.fail)
                           return Error::io;
                       if (s.request.operation == Operation::read) {
                           assert(data && capacity >= s.request.bytes);
                           std::memcpy(data, b.disk + s.request.lba * 512, s.request.bytes);
                       } else {
                           assert(!data);
                           std::memcpy(b.disk + s.request.lba * 512, s.bytes, s.request.bytes);
                       }
                       return Error::none;
                   },
                   [](void* p, Ticket ticket) {
                       auto& b = *static_cast<Backend*>(p);
                       auto& s = b.slots[ticket.slot];
                       assert(s.live && s.generation == ticket.generation);
                       if (b.uncertain)
                           return false;
                       s.live = false;
                       --b.active;
                       ++b.retired;
                       return true;
                   },
                   [](void* p, Ticket ticket, Lifecycle::State& state, Error& result) {
                       auto& s = static_cast<Backend*>(p)->slots[ticket.slot];
                       assert(s.live && s.generation == ticket.generation);
                       state = s.ready ? Lifecycle::State::complete : Lifecycle::State::active;
                       result = Error::none;
                       return Error::none;
                   },
                   [](void* p) { return static_cast<Backend*>(p)->sequence; },
                   [](void* p, uint64_t sequence, uint64_t) {
                       auto& b = *static_cast<Backend*>(p);
                       if (sequence != b.sequence)
                           return true;
                       Backend::Slot* newest = nullptr;
                       for (auto& s : b.slots)
                           if (s.live && !s.ready && (!newest || s.generation > newest->generation))
                               newest = &s;
                       assert(newest);
                       newest->ready = true;
                       // Errors stop admission; make all existing work drainable too.
                       if (b.fail || b.uncertain)
                           for (auto& s : b.slots)
                               s.ready = true;
                       ++b.sequence;
                       return true;
                   }};
    const auto* device =
        register_device({512, 512, 128, true, true, WritePersistence::flush, 13}, &b, ops);
    WriteOwner owner;
    assert(device && acquire_write(*device, owner));
    unsigned char input[32][4096], output[32][4096], scratch[65536];
    ReadSpan reads[32];
    WriteSpan writes[32];
    auto copy = [](void* out, const void* in, size_t n) { std::memcpy(out, in, n); };
    for (unsigned i = 0; i < 32; ++i) {
        std::memset(input[i], i + 1, 4096);
        reads[i] = {i * 8192, output[i], 4096};
        writes[i] = {i * 8192, input[i], 4096};
    }
    for (bool fallback : {false, true}) {
        b = {};
        b.refuse_ordinary = fallback;
        assert(write_scattered(*device, writes, 32, scratch, sizeof(scratch), 4, &owner, copy) ==
               Error::none);
        assert(b.submitted == 32 && b.retired == 32 && !b.active);
        assert(b.peak == (fallback ? 1u : 4u) && b.reserved == (fallback ? 32u : 0u));
        b.submitted = b.retired = b.active = b.peak = b.reserved = 0;
        assert(read_scattered(*device, reads, 32, scratch, sizeof(scratch), 4, &owner, copy) ==
               Error::none);
        assert(b.submitted == 32 && b.retired == 32 && !b.active);
        assert(!std::memcmp(input, output, sizeof(input)));
    }
    // A deeper device and a failed slot allocation both preserve exact
    // completion ownership, even when the newest ticket always finishes first.
    for (bool pressure : {false, true}) {
        b = {};
        kernel::memory::refuse_allocations = pressure;
        assert(write_scattered(*device, writes, 32, scratch, sizeof(scratch), 0, &owner, copy) ==
               Error::none);
        assert(b.peak == (pressure ? 4u : 13u) && b.retired == 32 && !b.active);
        b.retired = b.submitted = b.peak = 0;
        assert(read_scattered(*device, reads, 32, scratch, sizeof(scratch), 0, &owner, copy) ==
               Error::none);
        kernel::memory::refuse_allocations = false;
        assert(b.peak == (pressure ? 4u : 13u) && b.retired == 32 && !b.active);
        assert(!std::memcmp(input, output, sizeof(input)));
    }
    // Submission returns with every ticket retained and no destination touched.
    // Out-of-order completions continue to refill after resuming the same owner.
    b = {};
    std::memset(output, 0x77, sizeof(output));
    {
        detail::RangeWindow<false, ReadSpan> window(*device, reads, 32, scratch, sizeof(scratch), 4,
                                                    &owner, copy, Service::ordinary);
        window.submit_only();
        assert(window.outstanding() == 4 && !window.done() && b.submitted == 4);
        assert(b.sequence == 0 && output[0][0] == 0x77);
        assert(window.finish() == Error::none && window.done() && !b.active);
        assert(output[0][0] == 0 && b.retired == 32);
    }
    // Cancel only the unsubmitted suffix; accepted DMA drains without exposing
    // stale bytes in a destination whose layout proof has been revoked.
    b = {};
    b.discard = true;
    std::memset(output, 0x55, sizeof(output));
    {
        detail::RangeWindow<false, ReadSpan> window(*device, reads, 32, scratch, sizeof(scratch), 4,
                                                    &owner, copy, Service::ordinary);
        window.submit_only();
        window.discard();
        assert(window.finish() == Error::none && window.done());
        assert(b.submitted == 4 && b.retired == 4 && !b.active);
        for (const auto& page : output)
            for (auto byte : page)
                assert(byte == 0x55);
    }
    b = {};
    b.refuse_ordinary = true;
    {
        detail::RangeWindow<false, ReadSpan> speculative(*device, reads, 32, scratch,
                                                         sizeof(scratch), 4, &owner, copy,
                                                         Service::ordinary, false);
        speculative.submit_only();
        assert(speculative.done() && speculative.finish() == Error::no_memory);
        assert(!b.submitted && !b.reserved && !b.active);
    }
    // Partial admission must retain its suffix when ordinary credits disappear.
    // A later blocking drain can use reserved progress without replaying writes.
    b = {};
    b.discard = true; // Disable the out-of-order-only fixture assertion.
    {
        detail::RangeWindow<true, WriteSpan> pending(*device, writes, 32, scratch, sizeof(scratch),
                                                     4, &owner, copy, Service::ordinary, false);
        pending.submit_only();
        assert(b.submitted == 4);
        b.refuse_ordinary = true;
        for (auto& slot : b.slots)
            slot.ready = true;
        pending.advance(false);
        assert(!pending.done() && !b.active && b.retired == 4);
        assert(pending.result() == Error::none);
        pending.enable_progress();
        assert(pending.finish() == Error::none && pending.done());
        assert(b.submitted == 32 && b.retired == 32 && b.reserved == 28);
    }
    b = {};
    b.fail = true;
    assert(write_scattered(*device, writes, 32, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::io);
    assert(b.submitted == 4 && b.retired == 4 && !b.active);
    b = {};
    b.fail = b.uncertain = true;
    assert(write_scattered(*device, writes, 32, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::uncertain);
    assert(b.submitted == 4 && b.active == 4 && !release_write(owner));
    puts(
        "PASS: shared read/write completion refill, out-of-order retirement, reserved progress and error drains");
}
