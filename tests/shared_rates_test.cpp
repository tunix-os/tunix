#include <kernel/shared_rates.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <chrono>
using kernel::sched::SharedRates;

int main(int argc, char** argv) {
    auto solver = std::make_unique<SharedRates>();
    uint32_t weights[SharedRates::max_tasks]{};
    uint64_t masks[SharedRates::max_tasks]{}, rates[SharedRates::max_tasks]{};
    if (argc == 2 && !strcmp(argv[1], "--oracle")) {
        unsigned count;
        unsigned long long cpus;
        while (scanf("%u %llu", &count, &cpus) == 2) {
            assert(count <= SharedRates::max_tasks);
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
    assert(!solver->solve(weights, masks, SharedRates::max_tasks + 1, 1, rates));
    assert(!solver->solve(weights, masks, 1, 1, rates));
    assert(solver->solve(weights, masks, 0, 1, rates));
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
    for (unsigned i = 0; i < SharedRates::max_tasks; ++i) {
        weights[i] = 1024;
        masks[i] = UINT32_MAX;
    }
    assert(solver->solve(weights, masks, SharedRates::max_tasks, UINT32_MAX, rates));
    for (auto rate : rates)
        assert(rate == SharedRates::scale / 4);
    // Highest admitted CPU and both halves of the task bitmap are exercised.
    for (unsigned i = 0; i < SharedRates::max_tasks; ++i)
        masks[i] = 1ull << (i % 32);
    assert(solver->solve(weights, masks, SharedRates::max_tasks, UINT32_MAX, rates));
    for (auto rate : rates)
        assert(rate == SharedRates::scale / 4);
}
