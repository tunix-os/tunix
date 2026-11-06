#include <kernel/block_device.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace kernel::block;

struct Backend {
    struct Slot {
        Request request{};
        bool active = false;
        std::vector<unsigned char> data;
    } slots[4];

    std::vector<unsigned char> disk = std::vector<unsigned char>(256 * 512);
    unsigned submitted = 0, released = 0, waited = 0, active = 0, peak = 0;
    unsigned capacity = 4, refuse_after = ~0u;
    bool fail_wait = false, uncertain = false;
};

int main() {
    Backend b;
    Operations ops{[](void* p, const Request& r, const void* in, Ticket& t) {
                       auto& b = *static_cast<Backend*>(p);
                       assert(r.operation == Operation::write && r.service == Service::writeback);
                       if (b.active >= b.capacity || b.submitted >= b.refuse_after)
                           return Error::busy;
                       for (unsigned i = 0; i < 4; ++i)
                           if (!b.slots[i].active) {
                               auto& s = b.slots[i];
                               s.request = r;
                               s.active = true;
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
                       std::memcpy(b.disk.data() + s.request.lba * 512, s.data.data(),
                                   s.data.size());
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
    auto* device = register_device({256, 512, 128, true, true}, &b, ops);
    WriteOwner owner;
    assert(device && acquire_write(*device, owner));
    unsigned char input[16][4096], scratch[65536];
    WriteSpan spans[16];
    auto copy = [](void* out, const void* in, size_t n) { std::memcpy(out, in, n); };
    for (unsigned stride : {4096u, 8192u})
        for (unsigned depth : {1u, 4u}) {
            b = {};
            for (unsigned i = 0; i < 16; ++i) {
                std::memset(input[i], i + 1, 4096);
                spans[i] = {i * stride, input[i], 4096};
            }
            assert(write_scattered(*device, spans, 16, scratch, sizeof(scratch), depth, &owner,
                                   copy) == Error::none);
            assert(b.released == b.submitted && !b.active);
            assert(b.submitted == (stride == 4096 ? 1u : 16u));
            assert(b.peak == (stride == 4096 ? 1u : depth));
            for (unsigned i = 0; i < 16; ++i)
                for (unsigned j = 0; j < 4096; ++j)
                    assert(b.disk[i * stride + j] == i + 1);
        }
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
