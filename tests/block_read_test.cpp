// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <initializer_list>
#include <kernel/block_device.hpp>
#include <cassert>
#include <cstring>
#include <cstdio>
using namespace kernel::block;

struct Backend {
    struct Slot {
        Request request{};
        bool active = false;
    } slots[16];

    unsigned submitted = 0, waited = 0, released = 0, active = 0, peak = 0;
    unsigned refuse_after = ~0u;
    bool fail_wait = false, uncertain = false;
    Service expected_service = Service::ordinary;
};

static unsigned copies;

// An offset in either address space, a partial sector or a missing lifetime
// proof must not turn scattered cache frames into one writable buffer.
static void test_linear_reads() {
    unsigned char arena[3 * 4096]{};
    ReadSpan pair[] = {{512, arena + 4096, 4096}, {4608, arena + 8192, 4096}};
    const ReadDestination destination{arena, sizeof(arena)};
    auto run = destination.linear(pair, 2, 512, 8192);
    assert(run.offset == 512 && run.data == arena + 4096 && run.bytes == 8192);
    assert(!ReadDestination{}.linear(pair, 2, 512, 8192).data);
    const ReadDestination short_buffer{arena, sizeof(arena) - 1};
    assert(!short_buffer.linear(pair, 2, 512, 8192).data);
    assert(!destination.linear(nullptr, 2, 512, 8192).data);
    assert(!destination.linear(pair, 0, 512, 8192).data);
    assert(!destination.linear(pair, read_span_limit + 1, 512, 8192).data);
    assert(!destination.linear(pair, 2, 0, 8192).data);
    assert(!destination.linear(pair, 2, 4096, 8192).data);
    assert(!destination.linear(pair, 2, 512, 8191).data);
    pair[1].bytes = 4095;
    assert(!destination.linear(pair, 2, 512, 8192).data);
    pair[1] = {4608, arena + 7168, 4096};
    assert(!destination.linear(pair, 2, 512, 8192).data);
    pair[1] = {5120, arena + 8192, 4096};
    assert(!destination.linear(pair, 2, 512, 8192).data);
    pair[0].offset = UINT64_MAX - 4095;
    assert(!destination.linear(pair, 1, 512, 8192).data);
}

int main() {
    test_linear_reads();
    Backend backend;
    Operations ops{[](void* p, const Request& r, const void*, Ticket& t) {
                       auto& b = *static_cast<Backend*>(p);
                       assert(r.service == b.expected_service || r.service == Service::writeback);
                       if (b.submitted == b.refuse_after)
                           return Error::busy;
                       for (unsigned i = 0; i < 16; ++i)
                           if (!b.slots[i].active) {
                               b.slots[i] = {r, true};
                               t = {i, ++b.submitted};
                               if (++b.active > b.peak)
                                   b.peak = b.active;
                               return Error::none;
                           }
                       return Error::busy;
                   },
                   [](void*, Ticket) { return false; },
                   [](void* p, Ticket t, void* out, size_t bytes) {
                       auto& b = *static_cast<Backend*>(p);
                       const auto& r = b.slots[t.slot].request;
                       assert(b.slots[t.slot].active && r.bytes == bytes);
                       ++b.waited;
                       if (b.fail_wait)
                           return Error::io;
                       for (size_t i = 0; i < bytes; ++i)
                           static_cast<unsigned char*>(out)[i] = (r.lba * 512 + i) >> 9;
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
    const auto* device =
        register_device({256, 512, 128, true, true, WritePersistence::flush, 11}, &backend, ops);
    assert(device);
    unsigned char output[16][4096]{}, scratch[65536]{};
    ReadSpan spans[16];
    auto copier = [](void* out, const void* in, size_t bytes) {
        ++copies;
        std::memcpy(out, in, bytes);
    };
    for (unsigned stride : {4096u, 8192u}) {
        for (unsigned depth : {1u, 4u, 16u, 0u}) {
            backend = {};
            for (unsigned i = 0; i < 16; ++i)
                spans[i] = {i * stride, output[i], 4096};
            assert(read_scattered(*device, spans, 16, scratch, sizeof(scratch), depth, nullptr,
                                  copier) == Error::none);
            assert(!backend.active && backend.released == backend.submitted);
            assert(backend.submitted == (stride == 4096 ? 1u : 16u));
            assert(backend.peak == (stride == 4096 ? 1u : depth ? depth : 11u));
            for (unsigned i = 0; i < 16; ++i)
                for (unsigned j = 0; j < 4096; ++j)
                    assert(output[i][j] == uint8_t((i * stride + j) >> 9));
        }
    }
    assert(copies == 4 * 16); // Only merged reads scatter. Four depth policies.
    backend = {};
    spans[15].bytes = 4097;
    assert(read_scattered(*device, spans, 16, scratch, sizeof(scratch), 4) == Error::range &&
           !backend.submitted);
    spans[15].bytes = 4096;
    backend.refuse_after = 2;
    assert(read_scattered(*device, spans, 16, scratch, sizeof(scratch), 4) == Error::busy);
    assert(backend.waited == 2 && backend.released == 2 && !backend.active);
    backend = {};
    backend.fail_wait = true;
    assert(read_scattered(*device, spans, 16, scratch, sizeof(scratch), 4) == Error::io);
    assert(backend.waited == 4 && backend.released == 4 && !backend.active);
    backend = {};
    backend.expected_service = Service::writeback;
    assert(read_scattered(*device, spans, 8, scratch, sizeof(scratch), 1, nullptr, copier,
                          Service::writeback) == Error::none);
    assert(backend.peak == 1 && backend.released == 8);
    backend = {};
    backend.uncertain = true;
    assert(read_scattered(*device, spans, 16, scratch, sizeof(scratch), 4) == Error::uncertain);
    assert(backend.waited == 4 && backend.active == 4 && !backend.released);
    WriteOwner owner;
    assert(!acquire_write(*device, owner)); // Uncertain tickets retain media admission.
    puts(
        "PASS: merged/scattered canonical reads, depth bounds, partial admission and retained uncertainty");
}
