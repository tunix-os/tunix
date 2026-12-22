// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_device.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace kernel::block;

namespace {
constexpr unsigned pages = 130;

struct Backend {
    struct Slot {
        Request request{};
        bool live = false;
        unsigned char data[range_scratch_limit]{};
    } slots[4];

    unsigned char disk[1024 * 1024]{};
    unsigned submitted = 0, reserved = 0;
    bool refuse = false;
};

Backend backend;
unsigned char input[pages][4096], output[pages][4096], scratch[range_scratch_limit];
}

int main() {
    Operations ops{[](void* p, const Request& r, const void* data, Ticket& ticket) {
                       auto& b = *static_cast<Backend*>(p);
                       if (b.refuse && r.service == Service::ordinary)
                           return Error::no_memory;
                       assert(r.bytes <= (r.service == Service::writeback ? Queue::reserve_bytes
                                                                          : range_scratch_limit));
                       for (unsigned i = 0; i < 4; ++i)
                           if (!b.slots[i].live) {
                               auto& s = b.slots[i];
                               s.live = true;
                               s.request = r;
                               if (data)
                                   std::memcpy(s.data, data, r.bytes);
                               ticket = {i, ++b.submitted};
                               b.reserved += r.service == Service::writeback;
                               return Error::none;
                           }
                       return Error::busy;
                   },
                   [](void*, Ticket) { return false; },
                   [](void* p, Ticket ticket, void* data, size_t bytes) {
                       auto& b = *static_cast<Backend*>(p);
                       auto& s = b.slots[ticket.slot];
                       assert(s.live);
                       if (s.request.operation == Operation::read) {
                           assert(data && bytes >= s.request.bytes);
                           std::memcpy(data, b.disk + s.request.lba * 512, s.request.bytes);
                       } else {
                           assert(!data);
                           std::memcpy(b.disk + s.request.lba * 512, s.data, s.request.bytes);
                       }
                       return Error::none;
                   },
                   [](void* p, Ticket ticket) {
                       auto& s = static_cast<Backend*>(p)->slots[ticket.slot];
                       assert(s.live);
                       s.live = false;
                       return true;
                   }};
    const auto* device = register_device({2048, 512, 512, true, true}, &backend, ops);
    WriteOwner owner;
    assert(device && acquire_write(*device, owner));
    ReadSpan reads[pages];
    WriteSpan writes[pages];
    auto copy = [](void* out, const void* in, size_t n) { std::memcpy(out, in, n); };
    for (unsigned i = 0; i < pages; ++i) {
        std::memset(input[i], i + 1, 4096);
        reads[i] = {i * 4096, output[i], 4096};
        writes[i] = {i * 4096, input[i], 4096};
    }
    for (unsigned fallback = 0; fallback < 2; ++fallback) {
        backend = {};
        backend.refuse = fallback;
        assert(write_scattered(*device, writes, pages, scratch, sizeof(scratch), 4, &owner, copy) ==
               Error::none);
        assert(backend.submitted == (fallback ? 9u : 3u));
        assert(backend.reserved == (fallback ? 9u : 0u));
        backend.submitted = backend.reserved = 0;
        assert(read_scattered(*device, reads, pages, scratch, sizeof(scratch), 4, &owner, copy) ==
               Error::none);
        assert(backend.submitted == (fallback ? 9u : 3u));
        assert(!std::memcmp(input, output, sizeof(input)));
    }
    assert(release_write(owner));
    puts("PASS: 256-KiB range commands, tail merge and 64-KiB reserved fallback without replay");
}
