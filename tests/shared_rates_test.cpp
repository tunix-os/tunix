// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/shared_rates.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <chrono>
using kernel::sched::SharedRates;

int main(int argc, char** argv) {
    auto solver = std::make_unique<SharedRates>();
    uint32_t weights[SharedRates::fixture_tasks]{};
    uint64_t masks[SharedRates::fixture_tasks]{}, rates[SharedRates::fixture_tasks]{};
    if (argc == 2 && !strcmp(argv[1], "--oracle")) {
        unsigned count;
        unsigned long long cpus;
        while (scanf("%u %llu", &count, &cpus) == 2) {
            assert(count <= SharedRates::fixture_tasks);
            for (unsigned i = 0; i < count; ++i) {
                unsigned long long mask;
                assert(scanf("%u %llu", &weights[i], &mask) == 2);
                masks[i] = mask;
            }
            assert(solver->solve(weights, masks, count, cpus, rates));
            for (unsigned i = 0; i < count; ++i)
                printf("%llu%c", (unsigned long long)rates[i], i + 1 == count ? '\n' : ' ');
        }
        return 0;
    }
    assert(!solver->solve(weights, masks, SharedRates::fixture_tasks + 1, 1, rates));
    assert(!solver->solve(weights, masks, 1, 1, rates));
    assert(solver->solve(weights, masks, 0, 1, rates));
    // Physical IDs can be sparse. A two-CPU LLC needs all three possible
    // nonempty affinity groups, independent of their position in the mask.
    {
        SharedRates narrow;
        SharedRates::Workspace scratch;
        assert(scratch.prepare(2, SharedRates::fixture_tasks));
        assert(scratch.groups.size == 3 && scratch.flow.size == 6 && scratch.vertices.size == 7);
        narrow.provide(scratch);
        const uint64_t hi = uint64_t(1) << 63;
        const uint64_t affinity[]{1, hi, hi | 1};
        const uint32_t equal[]{1, 1, 1};
        uint64_t actual[3], expected[3];
        assert(narrow.solve(equal, affinity, 3, hi | 1, actual));
        assert(solver->solve(equal, affinity, 3, hi | 1, expected));
        assert(!memcmp(actual, expected, sizeof(actual)));
        // The same topology straddling words must produce identical rates.
        const uint64_t domain[]{1, 0, hi};
        const uint64_t wide[]{1, 0, 0, 0, 0, hi, 1, 0, hi};
        assert(narrow.solve(equal, wide, 3, domain, 3, actual));
        assert(!memcmp(actual, expected, sizeof(actual)));
        assert(!narrow.solve(equal, affinity, 3, hi | 3, actual));
    }
    {
        constexpr unsigned tasks = 257;
        SharedRates grown;
        SharedRates::Workspace scratch;
        assert(scratch.prepare(2, tasks) && scratch.flow.size == 6);
        grown.provide(scratch);
        uint32_t equal[tasks];
        uint64_t affinity[tasks], actual[tasks];
        for (unsigned i = 0; i < tasks; ++i) {
            equal[i] = 1;
            affinity[i] = i == tasks - 1 ? 3 : 1;
        }
        assert(grown.solve(equal, affinity, tasks, 3, actual));
        assert(actual[tasks - 1] == SharedRates::scale);
        for (unsigned i = 0; i < tasks - 1; ++i)
            assert(actual[i] == SharedRates::scale / 256);
    }
    const auto start = std::chrono::steady_clock::now();
    for (unsigned trial = 0; trial < 100; ++trial) {
        for (unsigned i = 0; i < 64; ++i) {
            weights[i] = 1 + ((i * 1459 + trial * 71) % 65536);
            masks[i] = i < 24 ? 1ull << (i % 4) : i < 40 ? 0xff : 0xffff;
        }
        assert(solver->solve(weights, masks, 64, 0xffff, rates));
        uint64_t total = 0;
        for (unsigned i = 0; i < 64; ++i) {
            const auto rate = rates[i];
            assert(rate && rate <= SharedRates::scale);
            total += rate;
        }
        assert(total <= 16 * SharedRates::scale && 16 * SharedRates::scale - total < 8192);
    }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    printf(
        "Shared rates: admission, 64-task/16-CPU capacity passed; mean host solve ns=%lld flows=%llu\n",
        (long long)(ns / 100), (unsigned long long)solver->flows());
    for (unsigned i = 0; i < SharedRates::fixture_tasks; ++i) {
        weights[i] = 1024;
        masks[i] = UINT32_MAX;
    }
    assert(solver->solve(weights, masks, SharedRates::fixture_tasks, UINT32_MAX, rates));
    for (auto rate : rates)
        assert(rate == SharedRates::scale / 4);
    // Highest admitted CPU and both halves of the task bitmap are exercised.
    for (unsigned i = 0; i < SharedRates::fixture_tasks; ++i)
        masks[i] = 1ull << (i % 32);
    assert(solver->solve(weights, masks, SharedRates::fixture_tasks, UINT32_MAX, rates));
    for (auto rate : rates)
        assert(rate == SharedRates::scale / 4);
}
