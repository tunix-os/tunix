// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_hierarchy.hpp>
#include <array>
#include <cassert>
#include <cstdio>

using namespace kernel::sched;

namespace {
FairLane* spare = nullptr;
const FairHierarchy::Pool pool{[] {
                                   assert(spare);
                                   auto* lane = spare;
                                   spare = lane->spare;
                                   return lane;
                               },
                               [](FairLane* lane) {
                                   lane->spare = spare;
                                   spare = lane;
                               }};

constexpr uint64_t quantum = 100000;
constexpr unsigned duration = 24000; // 2.4 s of continuously runnable CPU work.
constexpr WorkloadPath editor_path{{1, 3, 5}}, build_path{{1, 3, 6}}, other_user{{2, 4, 7}};

void test_share(unsigned workers, bool cross_user, unsigned ratio = 1) {
    auto path = editor_path;
    path.weights[2] = 1024 * ratio;
    FairHierarchy cpu(nullptr, pool);
    std::array<FairTask, 33> tasks;
    std::array<unsigned, 33> runtime{};
    for (unsigned i = 0; i <= workers; ++i) {
        assert(tasks[i].initialize(i + 1, 1024, 5000000));
        assert(cpu.admit(tasks[i], 0, 0, i == 0 ? path : cross_user ? other_user : build_path));
    }
    for (unsigned i = 0; i < duration; ++i) {
        FairTask* next;
        const auto now = i * quantum;
        assert(cpu.begin(now, next, 0) && next);
        ++runtime[next - tasks.data()];
        assert(cpu.stop(now + quantum, FairStop::ready));
    }
    const auto editor = runtime[0];
    const auto bound = duration / 40;
    const auto target = duration * ratio / (1 + ratio);
    assert(editor > target - bound && editor < target + bound);
    unsigned least = duration;
    for (unsigned i = 1; i <= workers; ++i) {
        if (runtime[i] < least)
            least = runtime[i];
    }
    assert(least * workers > duration / (2 + ratio));
    printf("P7 share %s workers=%u editor=%.2f%% least-worker=%.2f%%\n",
           cross_user ? "cross-user" : "same-user", workers, 100.0 * editor / duration,
           100.0 * least / duration);
    for (unsigned i = 0; i <= workers; ++i) {
        int64_t lag;
        assert(cpu.extract(tasks[i], duration * quantum, lag));
    }
    assert(!cpu.ready());
}

void test_mixed_membership() {
    FairHierarchy cpu(nullptr, pool);
    FairTask system, job, application;
    const WorkloadPath job_path{{1, 3, 5, 8}};
    // The numeric ID of a direct thread may equal a sibling's proxy ID.
    assert(system.initialize(1, 1024, 5000000));
    assert(application.initialize(8, 1024, 5000000));
    assert(job.initialize(9, 1024, 5000000));
    assert(cpu.admit(system, 0, 0, {}));
    assert(cpu.admit(application, 0, 0, editor_path));
    assert(cpu.admit(job, 0, 0, job_path));
    FairTask* chosen;
    assert(cpu.begin(0, chosen, 0) && chosen == &system);
    // Removing the last ready descendant withdraws the proxy at its parent.
    int64_t lag;
    assert(cpu.extract(job, quantum, lag) && cpu.ready() == 1);
    assert(cpu.extract(application, quantum, lag) && !cpu.ready());
    FairDecision decision;
    assert(cpu.observe(2 * quantum, decision) && decision.after_ns == UINT64_MAX);
    assert(cpu.admit(job, 2 * quantum, lag, job_path));
    assert(cpu.stop(3 * quantum, FairStop::retired));
    assert(cpu.begin(3 * quantum, chosen, 0) && chosen == &job);
    assert(cpu.stop(4 * quantum, FairStop::retired));
}

void test_migration() {
    FairHierarchy a(nullptr, pool), b(nullptr, pool);
    FairTask editor, remaining, moved;
    assert(editor.initialize(5, 1024, 5000000));
    assert(remaining.initialize(6, 1024, 5000000));
    assert(moved.initialize(7, 1024, 5000000));
    assert(a.admit(editor, 0, 0, editor_path));
    assert(a.admit(remaining, 0, 0, build_path));
    assert(a.admit(moved, 0, 0, build_path));
    FairTask* next;
    assert(a.begin(0, next, 0) && next == &editor);
    assert(a.stop(quantum, FairStop::blocked));
    int64_t lag;
    assert(a.extract(moved, quantum, lag) && b.admit(moved, quantum, lag, build_path));
    assert(a.begin(quantum, next, 0) && next == &remaining);
    assert(b.begin(quantum, next, 0) && next == &moved);
    FairDecision decision;
    assert(a.observe(2 * quantum, decision) && !decision.preempt);
    assert(b.observe(2 * quantum, decision) && !decision.preempt &&
           decision.after_ns == UINT64_MAX);
    assert(b.stop(3 * quantum, FairStop::ready));
    assert(b.relocate(moved, 3 * quantum, other_user) && b.matches(moved, other_user));
    assert(!a.owns(moved) && b.owns(moved));
    assert(a.wake(editor, 3 * quantum));
    assert(a.stop(4 * quantum, FairStop::retired));
    assert(a.begin(4 * quantum, next, 0) && next == &editor);
    assert(a.stop(5 * quantum, FairStop::retired));
    assert(b.extract(moved, 5 * quantum, lag));
    assert(!a.ready() && !b.ready());
    puts("P7 migration, membership relocation, and uncontended tickless progress passed");
}
}

int main() {
    // This model provisions exactly the worst-case credit associated with its fixture tasks.
    std::array<FairLane, 33 * WorkloadPath::levels> backing;
    for (auto& lane : backing)
        pool.release(&lane);
    for (const unsigned workers : {1u, 8u, 32u}) {
        test_share(workers, false);
        test_share(workers, false, 3);
        test_share(workers, true);
    }
    test_mixed_membership();
    test_migration();
    unsigned returned = 0;
    for (auto* lane = spare; lane; lane = lane->spare)
        ++returned;
    assert(returned == backing.size());
}
