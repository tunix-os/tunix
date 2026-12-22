// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/task_budget.hpp>
#include <cassert>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdio>

using namespace kernel::task_resource;

int main() {
    constexpr size_t gib = 1024ull * 1024 * 1024, typical_thread = 120 * 1024;
    constexpr auto desktop = boot_limits(8 * gib, typical_thread, 1ull << 20);
    constexpr auto large = boot_limits(64 * gib, typical_thread, 1ull << 20);
    static_assert(desktop.bytes == gib && desktop.threads == gib / typical_thread &&
                  desktop.processes == desktop.threads && desktop.threads > 5000);
    static_assert(large.bytes == 8 * gib && large.threads == 8 * gib / typical_thread);
    static_assert(boot_limits(SIZE_MAX, typical_thread, 1ull << 20).threads == 1ull << 20);
    constexpr auto pressure =
        boot_limits(8 * gib, typical_thread, 1ull << 20, {512, 256, 16 * 1024 * 1024, 0, 0, 0});
    static_assert(pressure.threads == 512 && pressure.processes == 256 &&
                  pressure.bytes == 16 * 1024 * 1024 && pressure.kernel_bytes == 4 * 1024 * 1024);

    Budget budget({4, 2, 100, 1, 1, 20});
    for (unsigned i = 0; i < 3; ++i)
        assert(budget.reserve(Kind::thread, Origin::user, 20));
    assert(!budget.reserve(Kind::thread, Origin::user, 1));
    assert(budget.reserve(Kind::thread, Origin::kernel, 20));
    assert(!budget.reserve(Kind::thread, Origin::kernel, 1));
    budget.transition(Kind::thread, Phase::reserved, Phase::live);
    budget.transition(Kind::thread, Phase::live, Phase::retiring);
    assert(!budget.reserve(Kind::thread, Origin::kernel, 1));
    budget.release(Kind::thread, Origin::kernel, Phase::retiring, 20);
    assert(budget.reserve(Kind::process, Origin::user, 20));
    assert(!budget.reserve(Kind::process, Origin::user, 1));
    assert(budget.reserve(Kind::process, Origin::kernel, 20));
    assert(budget.statistics().bytes == 100);
    for (unsigned i = 0; i < 3; ++i)
        budget.release(Kind::thread, Origin::user, Phase::reserved, 20);
    budget.release(Kind::process, Origin::user, Phase::reserved, 20);
    budget.release(Kind::process, Origin::kernel, Phase::reserved, 20);
    assert(!budget.statistics().bytes && !budget.statistics().threads.count());

    Budget bytes({100, 100, 10, 1, 1, 2});
    assert(!bytes.reserve(Kind::thread, Origin::kernel, SIZE_MAX));
    assert(bytes.reserve(Kind::thread, Origin::user, 8));
    assert(!bytes.reserve(Kind::process, Origin::user, 1));
    assert(bytes.reserve(Kind::process, Origin::kernel, 2));
    assert(!bytes.reserve(Kind::process, Origin::kernel, 1));
    Budget metadata({1, 1, 10, 0, 0, 2});
    assert(metadata.reserve(Kind::metadata, Origin::user, 8));
    assert(!metadata.reserve(Kind::metadata, Origin::user, 1));
    assert(metadata.reserve(Kind::metadata, Origin::kernel, 2));
    metadata.transition(Kind::metadata, Phase::reserved, Phase::live);
    metadata.release(Kind::metadata, Origin::user, Phase::live, 8);
    metadata.release(Kind::metadata, Origin::kernel, Phase::reserved, 2);
    assert(!metadata.statistics().bytes && !metadata.statistics().metadata.count());
    // Shadow backing shares the byte cap without being counted as metadata or
    // as an additional task. Retirement keeps its reservation until release.
    assert(metadata.reserve(Kind::backing, Origin::user, 8));
    assert(metadata.statistics().backing.bytes == 8 && !metadata.statistics().metadata.bytes);
    assert(!metadata.reserve(Kind::metadata, Origin::user, 1));
    metadata.transition(Kind::backing, Phase::reserved, Phase::live);
    assert(metadata.resize_user_backing(8, 4));
    assert(metadata.reserve(Kind::metadata, Origin::user, 2));
    assert(!metadata.resize_user_backing(4, SIZE_MAX));
    assert(!metadata.resize_user_backing(4, 7));
    assert(metadata.resize_user_backing(4, 6));
    assert(metadata.statistics().backing.live == 1 && metadata.statistics().user_bytes == 8);
    metadata.release(Kind::metadata, Origin::user, Phase::reserved, 2);
    assert(metadata.resize_user_backing(6, 8));
    metadata.transition(Kind::backing, Phase::live, Phase::retiring);
    assert(metadata.statistics().backing.retiring == 1);
    metadata.release(Kind::backing, Origin::user, Phase::retiring, 8);
    assert(!metadata.statistics().bytes && !metadata.statistics().user_backing);
    IdentitySequence ids(UINT64_MAX - 1);
    assert(ids.take() == UINT64_MAX - 1 && ids.take() == UINT64_MAX);
    assert(!ids.take() && !ids.take());

    // The production ledger is serialized by a short lock. Exercise the same
    // reservation/lifecycle contract with competing callers and tight budgets.
    Budget concurrent({4, 4, 400, 1, 1, 100});
    std::mutex lock;
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 8; ++i) {
        workers.emplace_back([&, i] {
            const auto origin = i & 1 ? Origin::user : Origin::kernel;
            for (unsigned n = 0; n < 10000; ++n) {
                {
                    std::lock_guard guard(lock);
                    if (!concurrent.reserve(Kind::thread, origin, 100))
                        continue;
                    concurrent.transition(Kind::thread, Phase::reserved, Phase::live);
                    assert(concurrent.statistics().bytes <= 400);
                    assert(concurrent.statistics().user_threads <= 3);
                }
                std::this_thread::yield();
                {
                    std::lock_guard guard(lock);
                    concurrent.transition(Kind::thread, Phase::live, Phase::retiring);
                    concurrent.release(Kind::thread, origin, Phase::retiring, 100);
                }
            }
        });
    }
    for (auto& worker : workers)
        worker.join();
    assert(!concurrent.statistics().bytes && !concurrent.statistics().threads.count());
    std::puts("task budget: admission, retirement, rollback, concurrency and ID exhaustion passed");
}
