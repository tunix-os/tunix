// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_device.hpp>
#include <kernel/block_range.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace kernel::block;

static bool retired;

static void retire(WriteSnapshot*) {
    assert(!retired);
    retired = true;
}

struct Backend {
    struct Slot {
        Request request{};
        bool active = false;
        std::vector<unsigned char> data;
        const void* borrowed = nullptr;
    } slots[16];

    std::vector<unsigned char> disk = std::vector<unsigned char>(256 * 512);
    unsigned submitted = 0, released = 0, waited = 0, active = 0, peak = 0;
    unsigned capacity = 4, refuse_after = ~0u;
    bool fail_wait = false, uncertain = false;
    Error refuse_loan = Error::none;
};

int main() {
    Backend b;
    Operations ops{[](void* p, const Request& r, const void* in, Ticket& t) {
                       auto& b = *static_cast<Backend*>(p);
                       assert(r.operation == Operation::write);
                       if (b.active >= b.capacity || b.submitted >= b.refuse_after)
                           return Error::busy;
                       for (unsigned i = 0; i < 16; ++i)
                           if (!b.slots[i].active) {
                               auto& s = b.slots[i];
                               s.request = r;
                               s.active = true;
                               s.borrowed = nullptr;
                               s.data.assign(static_cast<const unsigned char*>(in),
                                             static_cast<const unsigned char*>(in) + r.bytes);
                               t = {i, ++b.submitted};
                               if (++b.active > b.peak)
                                   b.peak = b.active;
                               return Error::none;
                           }
                       return Error::busy;
                   },
                   [](void*, Ticket) { return false; },
                   [](void* p, Ticket t, void*, size_t) {
                       auto& b = *static_cast<Backend*>(p);
                       auto& s = b.slots[t.slot];
                       assert(s.active);
                       ++b.waited;
                       if (b.fail_wait)
                           return Error::io;
                       std::memcpy(b.disk.data() + s.request.lba * 512,
                                   s.borrowed ? s.borrowed : s.data.data(), s.request.bytes);
                       return Error::none;
                   },
                   [](void* p, Ticket t) {
                       auto& b = *static_cast<Backend*>(p);
                       if (b.uncertain)
                           return false;
                       assert(b.slots[t.slot].active);
                       b.slots[t.slot].active = false;
                       --b.active;
                       ++b.released;
                       return true;
                   }};
    ops.submit_snapshot = [](void* p, const Request& r, const void* in, Ticket& t) {
        auto& b = *static_cast<Backend*>(p);
        assert(r.operation == Operation::write && r.service == Service::ordinary);
        if (b.refuse_loan != Error::none)
            return b.refuse_loan;
        if (b.active)
            return Error::busy;
        auto& s = b.slots[0];
        s.request = r;
        s.active = true;
        s.borrowed = in;
        t = {0, ++b.submitted};
        ++b.active;
        return Error::none;
    };
    auto* device =
        register_device({256, 512, 128, true, true, WritePersistence::flush, 11}, &b, ops);
    WriteOwner owner;
    assert(device && acquire_write(*device, owner));
    unsigned char input[16][4096], scratch[65536];
    WriteSpan spans[16];
    auto copy = [](void* out, const void* in, size_t n) { std::memcpy(out, in, n); };
    for (unsigned stride : {4096u, 8192u})
        for (unsigned depth : {1u, 4u, 16u, 0u}) {
            b = {};
            b.capacity = 16;
            for (unsigned i = 0; i < 16; ++i) {
                std::memset(input[i], i + 1, 4096);
                spans[i] = {i * stride, input[i], 4096};
            }
            assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), depth, &owner,
                                   copy) == Error::none);
            assert(b.released == b.submitted && !b.active);
            assert(b.submitted == (stride == 4096 ? 1u : 16u));
            assert(b.peak == (stride == 4096 ? 1u : depth ? depth : 11u));
            for (unsigned i = 0; i < 16; ++i)
                for (unsigned j = 0; j < 4096; ++j)
                    assert(b.disk[i * stride + j] == i + 1);
        }
    {
        b = {};
        WriteSnapshot image(input, sizeof(input), retire);
        Io first, refused;
        const Request r{Operation::write, 0, 16, 8192};
        assert(submit(*device, r, input[15], refused, &owner, &image) == Error::invalid);
        assert(submit(*device, r, input[1], first, &owner, &image) == Error::none);
        assert(submit(*device, r, input[2], refused, &owner, &image) == Error::busy);
        image.put(); // Caller retires before driver CPU consumption.
        assert(!retired && wait(first) == Error::none &&
               !std::memcmp(b.disk.data(), input[1], 8192));
        b.uncertain = true;
        assert(!release(first) && !retired);
        b.uncertain = false;
        assert(release(first) && retired);
    }
    for (bool split : {true, false}) {
        b = {};
        retired = false;
        WriteSnapshot image(input, sizeof(input), retire);
        WriteSpan pair[]{{0, input[0], 4096}, {4096, input[split ? 2 : 1], 4096}};
        detail::RangeWindow<true, WriteSpan> window(*device, pair, 2, scratch, sizeof(scratch), 4,
                                                    &owner, copy, Service::ordinary, true, &image);
        window.submit_only();
        assert(!window.done() && bool(b.slots[0].borrowed) == !split);
        assert(window.finish() == Error::none && !retired);
        assert(!std::memcmp(b.disk.data() + 4096, pair[1].data, 4096));
        image.put();
        assert(retired);
    }
    // Sixteen contiguous pages can use one loan even with two pages
    // of gather space. A discontinuity after a long direct run must
    // start a fresh command, never overrun scratch or reorder the tail.
    for (bool scattered : {false, true}) {
        b = {};
        retired = false;
        WriteSnapshot image(input, sizeof(input), retire);
        WriteSpan batch[16];
        for (unsigned i = 0; i < 16; ++i)
            batch[i] = {i * 4096, input[scattered && i >= 14 ? (i ^ 1) : i], 4096};
        detail::RangeWindow<true, WriteSpan> window(*device, batch, 16, scratch, 8192, 4, &owner,
                                                    copy, Service::ordinary, true, &image);
        window.submit_only();
        assert(b.slots[0].borrowed == input);
        assert(b.slots[0].request.bytes == (scattered ? 14 : 16) * 4096);
        assert(window.finish() == Error::none && b.submitted == (scattered ? 2u : 1u));
        for (auto& span : batch)
            assert(!std::memcmp(b.disk.data() + span.offset, span.data, span.bytes));
        image.put();
        assert(retired);
    }
    // The larger loan can be refused before admission. The reserve
    // still covers only 64 KiB, and each accepted byte is consumed once.
    for (auto refusal : {Error::none, Error::busy, Error::no_memory}) {
        b = {};
        retired = false;
        b.refuse_loan = refusal;
        std::vector<unsigned char> bytes(128 * 1024);
        WriteSnapshot image(bytes.data(), bytes.size(), retire);
        WriteSpan batch[32];
        for (unsigned i = 0; i < 32; ++i) {
            std::memset(bytes.data() + i * 4096, i + 1, 4096);
            batch[i] = {i * 4096, bytes.data() + i * 4096, 4096};
        }
        detail::RangeWindow<true, WriteSpan> window(*device, batch, 32, scratch, 8192, 4, &owner,
                                                    copy, Service::ordinary, true, &image);
        assert(window.finish() == Error::none);
        assert(b.submitted == 2 && b.released == 2 && bytes == b.disk);
        assert(b.slots[0].request.service ==
               (refusal == Error::none ? Service::ordinary : Service::writeback));
        image.put();
        assert(retired);
    }
    puts("PASS: sealed write lifetime, slice validation, gather fallback and uncertain release");
    b = {};
    b.capacity = 2; // Queue pressure drains accepted requests, then submits only the suffix.
    assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::none);
    assert(b.submitted == 16 && b.peak == 2 && b.released == 16);
    b = {};
    spans[15].bytes = 4097;
    assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::range);
    assert(!b.submitted);
    spans[15].bytes = 4096;
    b.refuse_after = 0;
    assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::busy);
    b = {};
    b.refuse_after = 2;
    assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::io);
    assert(b.released == 2 && !b.active);
    b = {};
    b.fail_wait = true;
    assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::io);
    assert(b.waited == 4 && b.released == 4);
    b = {};
    b.uncertain = true;
    assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), 4, &owner, copy) ==
           Error::uncertain);
    assert(b.active == 4 && !b.released && !release_write(owner));
    puts(
        "PASS: merged asynchronous writes, bounded depth, snapshots, suffix retry and retained uncertainty");
}
