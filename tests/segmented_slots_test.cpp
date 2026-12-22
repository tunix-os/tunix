// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/segmented_slots.hpp>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {
std::atomic<bool> fail{};
std::atomic<unsigned> allocations{};
}

namespace kernel::memory {
void* allocate(size_t bytes, size_t) {
    if (fail.load())
        return nullptr;
    auto* p = std::malloc(bytes);
    if (p)
        ++allocations;
    return p;
}

bool deallocate(void* p) {
    if (p) {
        --allocations;
        std::free(p);
    }
    return true;
}
}

struct Record {
    unsigned value = 17;
};

using Slots = kernel::SegmentedSlots<Record, 4, 128>;

int main() {
    Slots table;
    auto* first = &table[0];
    fail = true;
    assert(!Slots::prepare() && table.size() == 4 && !allocations);
    fail = false;
    // Competing growers allocate outside publication exclusion. Readers observe
    // fully initialized storage; every previously published address stays valid.
    std::mutex publication;
    std::atomic<unsigned> finished{};
    auto grow = [&] {
        for (;;) {
            auto* prepared = Slots::prepare();
            assert(prepared);
            bool published;
            {
                std::lock_guard guard(publication);
                published = table.publish(prepared);
            }
            if (!published) {
                Slots::discard(prepared);
                break;
            }
        }
        ++finished;
    };
    std::thread a(grow), b(grow);
    while (finished != 2)
        for (auto& record : table)
            assert(record.value == 17);
    a.join();
    b.join();
    assert(table.size() == 128 && &table[0] == first && allocations == 31);
    unsigned count = 0;
    for (auto& record : table) {
        assert(record.value == 17);
        ++count;
    }
    assert(count == 128);
    table.reclaim();
    assert(table.size() == 4 && !allocations && &table[0] == first);
    puts(
        "segmented slots: OOM, bounded growth, concurrent publication and stable addresses passed");
}
