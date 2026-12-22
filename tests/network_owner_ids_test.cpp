// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/socket_ids.hpp"
#include "userspace/services/network/owner_matrix.hpp"
#include <algorithm>
#include <assert.h>
#include <stdio.h>
#include <thread>
#include <vector>
#include <memory>

// Exercise the actual startup-sized SPSC matrix with ownership-bearing values.
// Each row and column has one owner, including the self-directed lanes.
static void matrices(unsigned count) {
    using Value = std::unique_ptr<uint64_t>;
    network::ByteBudget budget(UINT64_MAX);
    network::runtime::OwnerMatrix<Value, 8> lanes;
    assert(!lanes.initialize(0, budget) && !lanes.initialize(65537, budget));
    assert(lanes.initialize(count, budget) && !lanes.initialize(count, budget));
    std::vector<std::thread> workers;
    constexpr unsigned rounds = 256;
    for (unsigned producer = 0; producer < count; ++producer)
        workers.emplace_back([&, producer] {
            for (unsigned round = 0; round < rounds; ++round)
                for (unsigned consumer = 0; consumer < count; ++consumer) {
                    auto item = std::make_unique<uint64_t>((uint64_t(producer) << 32) | round);
                    while (!lanes[producer][consumer].push(item)) {
                        assert(item); // Full queues cannot consume the caller's pin.
                        std::this_thread::yield();
                    }
                    assert(!item);
                }
            for (unsigned consumer = 0; consumer < count; ++consumer)
                lanes[producer][consumer].close();
        });
    for (unsigned consumer = 0; consumer < count; ++consumer)
        workers.emplace_back([&, consumer] {
            for (unsigned round = 0; round < rounds; ++round)
                for (unsigned producer = 0; producer < count; ++producer) {
                    Value item;
                    while (!lanes[producer][consumer].pop(item))
                        std::this_thread::yield();
                    assert(item && *item == ((uint64_t(producer) << 32) | round));
                }
        });
    for (auto& worker : workers)
        worker.join();
    for (unsigned from = 0; from < count; ++from)
        for (unsigned to = 0; to < count; ++to)
            assert(lanes[from][to].drained());
}

static void burst_and_pressure() {
    using Value = std::unique_ptr<unsigned>;
    network::ByteBudget budget(0);
    {
        network::runtime::GrowingOwnerQueue<Value, 4> lane(budget);
        auto next = std::make_unique<unsigned>();
        for (unsigned i = 0; i < 4; ++i) {
            *next = i;
            assert(lane.push(next) && !next);
            next = std::make_unique<unsigned>();
        }
        *next = 4;
        assert(!lane.available() && !lane.push(next) && next && *next == 4);
        budget.limit(1u << 20);
        for (unsigned i = 4; i < 257; ++i) {
            *next = i;
            assert(lane.push(next) && !next);
            next = std::make_unique<unsigned>();
        }
        assert(lane.occupancy() == 257);
        const auto peak = budget.used();
        for (unsigned i = 0; i < 257; ++i)
            assert(lane.pop(next) && *next == i);
        assert(lane.empty() && budget.used() < peak);
        budget.limit(0); // Prevent new allocations without dropping accepted work.
        for (unsigned i = 0; i < 64; ++i) {
            *next = i;
            assert(lane.available() && lane.push(next) && lane.pop(next) && *next == i);
        }
        lane.close();
        assert(lane.drained() && !lane.push(next));
    }
    assert(!budget.used());
}

int main() {
    burst_and_pressure();
    using namespace network::socket;
    for (unsigned count : {0, 3, 5, 17, 131072}) {
        OwnerLayout bad(count);
        Tokens tokens(1, count);
        assert(!bad.count() && !bad.encode(1, 0) && bad.owner(1) == UINT32_MAX);
        assert(!tokens.endpoint(0));
    }
    Tokens legacy;
    assert(legacy.endpoint(0) == 2 && legacy.endpoint(1) == 5);
    assert(!legacy.endpoint(2) && legacy.endpoint(0) == 6);
    for (unsigned count : {1, 2, 4, 8, 16, 32}) {
        matrices(count);
        OwnerLayout layout(count);
        Tokens tokens(1, count);
        assert(layout.owner(0) == UINT32_MAX && !layout.encode(0, 0));
        assert(!layout.encode(1, count));
        if (count > 1)
            assert(!layout.encode(layout.maximum_counter() + 1, 0));
        for (unsigned owner = 0; owner < count; ++owner)
            assert(layout.owner(layout.encode(layout.maximum_counter(), owner)) == owner);
        std::vector<std::vector<uint64_t>> ids(count);
        std::vector<std::thread> workers;
        for (unsigned owner = 0; owner < count; ++owner)
            workers.emplace_back([&, owner] {
                for (unsigned i = 0; i < 2048; ++i) {
                    const auto id = tokens.endpoint(owner);
                    assert(id && layout.owner(id) == owner);
                    ids[owner].push_back(id);
                }
            });
        for (auto& worker : workers)
            worker.join();
        std::vector<uint64_t> all;
        for (const auto& values : ids)
            all.insert(all.end(), values.begin(), values.end());
        std::sort(all.begin(), all.end());
        assert(std::adjacent_find(all.begin(), all.end()) == all.end());
    }
    puts("PASS: startup owner layouts, legacy identity, bounds and concurrent uniqueness");
}
