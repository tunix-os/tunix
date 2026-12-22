// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/id_index.hpp>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdio>

struct Memory {
    using Lock = std::mutex;
    using Guard = std::lock_guard<Lock>;
    static inline std::atomic<size_t> live = 0;
    static inline std::atomic<int> fail = -1;

    static void* allocate(size_t bytes, size_t) {
        auto n = fail.load();
        if (n >= 0 && fail.fetch_sub(1) == 0)
            return nullptr;
        auto* result = std::malloc(bytes);
        if (result)
            ++live;
        return result;
    }

    static void deallocate(void* pointer) {
        --live;
        std::free(pointer);
    }
};

using Index = kernel::IdIndex<uint64_t, Memory>;

int main() {
    // Missing-directory and missing-leaf allocation both leave no reservation.
    for (int step = 0; step < 2; ++step) {
        Index index;
        Memory::fail = step;
        assert(index.reserve().error == Index::Error::memory);
        assert(!index.statistics().reserved && index.clear());
        assert(!Memory::live);
    }
    Memory::fail = -1;
    for (unsigned maximum : {0u, 1u, 63u, 64u, 255u, 256u, 257u}) {
        Index index(maximum);
        std::vector<Index::Identity> ids;
        for (unsigned i = 0; i < maximum; ++i) {
            auto result = index.reserve();
            assert(result.error == Index::Error::none);
            ids.push_back(result.identity);
        }
        assert(index.reserve().error == Index::Error::exhausted);
        for (auto id : ids)
            assert(index.release(id));
        assert(index.clear());
    }
    {
        Index index;
        std::vector<Index::Identity> ids;
        for (unsigned n = 1; n <= 65536; ++n) {
            auto result = index.reserve();
            assert(result.error == Index::Error::none && result.identity.number == n);
            assert(!index.visit(result.identity, [](uint64_t) {}));
            assert(index.publish(result.identity, n));
            assert(!index.publish(result.identity, n));
            ids.push_back(result.identity);
        }
        assert(index.statistics().published == 65536 && !index.clear());
        for (auto identity : ids) {
            assert(
                index.visit(identity, [&](uint64_t value) { assert(value == identity.number); }));
            assert(index.release(identity) && !index.release(identity));
        }
        auto reused = index.reserve().identity;
        assert(reused.number == ids[0].number && reused.generation > ids[0].generation);
        assert(index.publish(reused, 42));
        assert(!index.visit(ids[0], [](uint64_t) {}));
        assert(!index.release(ids[0]));
        assert(index.release(reused) && index.clear());
    }
    // Cross the directory boundary as well as leaf/bitmap boundaries. This
    // allocates identities only; it is not a million-task guest qualification.
    {
        Index index((1u << 20) + 1);
        std::vector<Index::Identity> ids;
        for (unsigned i = 1; i <= (1u << 20) + 1; ++i) {
            auto result = index.reserve();
            assert(result.error == Index::Error::none && result.identity.number == i);
            ids.push_back(result.identity);
        }
        assert(index.reserve().error == Index::Error::exhausted);
        for (auto id : ids)
            assert(index.release(id));
        assert(index.clear());
    }
    // A small generation type exercises the actual terminal-generation path.
    {
        kernel::IdIndex<uint64_t, Memory, uint8_t> index;
        for (unsigned n = 1; n <= 255; ++n) {
            auto id = index.reserve().identity;
            assert(id.number == 1 && id.generation == n);
            assert(index.release(id));
        }
        auto id = index.reserve().identity;
        assert(id.number == 2 && index.release(id) && index.clear());
    }
    {
        Index index;
        std::atomic<bool> stop = false;
        std::vector<std::thread> workers;
        workers.emplace_back([&] {
            while (!stop.load())
                for (unsigned n = 1; n < 1024; ++n)
                    index.visit(n, [](uint64_t value) { assert(value); });
        });
        for (unsigned cpu = 0; cpu < 8; ++cpu)
            workers.emplace_back([&, cpu] {
                for (unsigned n = 0; n < 10000; ++n) {
                    auto result = index.reserve();
                    assert(result.error == Index::Error::none);
                    assert(index.publish(result.identity, cpu + 1));
                    assert(index.visit(result.identity,
                                       [&](uint64_t value) { assert(value == cpu + 1); }));
                    assert(index.release(result.identity));
                    assert(!index.visit(result.identity, [](uint64_t) {}));
                }
            });
        for (unsigned i = 1; i < workers.size(); ++i)
            workers[i].join();
        stop = true;
        workers[0].join();
        assert(!index.statistics().reserved && !index.statistics().published && index.clear());
    }
    assert(!Memory::live);
    std::puts(
        "identity index: 65536 entries, stale handles, allocation rollback and concurrent reuse passed");
}
