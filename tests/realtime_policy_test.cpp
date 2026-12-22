// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/realtime_policy.hpp>
#include <array>
#include <cassert>
#include <cstdio>

using namespace kernel::sched;

void runtime_budget() {
    RealtimeBudget budget;
    constexpr auto period = RealtimeBudget::period_ns;
    constexpr auto runtime = RealtimeBudget::runtime_ns;
    budget.refresh(0);
    assert(!budget.exhausted() && budget.exhaust_after(0) == runtime);
    // Sleep into the end of this window before running again. The next
    // exhaustion falls in the following window and needs no intermediate tick.
    budget.charge(0, runtime / 2);
    assert(budget.exhaust_after(period - 1) == runtime + 1);
    budget.charge(period - 1, period + 4);
    assert(!budget.exhausted() && budget.exhaust_after(period + 4) == runtime - 4);
    budget.charge(period + 4, period + runtime);
    assert(budget.exhausted() && budget.exhaust_after(period + runtime) == 0);
    assert(budget.replenish_after(period + runtime) == period - runtime);
    budget.refresh(2 * period);
    assert(!budget.exhausted() && budget.exhaust_after(2 * period) == runtime);

    // A sole realtime thread may run through several unobserved windows.
    // An ordinary arrival sees the usage in the current window immediately.
    budget.charge(2 * period, 7 * period + runtime + 1);
    assert(budget.exhausted());
    assert(budget.replenish_after(7 * period + runtime + 1) == period - runtime - 1);
    budget.refresh(UINT64_MAX);
    assert(!budget.exhausted() && budget.replenish_after(UINT64_MAX) > 0);
}

int main() {
    runtime_budget();
    RealtimeQueue queue, other_cpu;
    RealtimeEntity current, peer, urgent, invalid;
    assert(!queue.insert(invalid) && !invalid.configure(RealtimePolicy::fifo, 0));
    assert(!invalid.configure(RealtimePolicy::fifo, RealtimeEntity::max_priority + 1));
    assert(current.configure(RealtimePolicy::round_robin, 63));
    assert(peer.configure(RealtimePolicy::fifo, 63));
    assert(urgent.configure(RealtimePolicy::fifo, 64));

    constexpr uint64_t quantum = 100;
    assert(realtime_decision(queue, &current, quantum).after_ns == UINT64_MAX);
    assert(queue.insert(peer));
    assert(!other_cpu.remove(peer) && !other_cpu.insert(peer));
    assert(!peer.configure(RealtimePolicy::fifo, 62));
    assert(realtime_decision(queue, nullptr, quantum).preempt);
    assert(realtime_decision(queue, &current, quantum).after_ns == quantum);
    assert(!current.charge(40, quantum));
    assert(realtime_decision(queue, &current, quantum).after_ns == 60);
    assert(queue.insert(urgent));
    assert(realtime_decision(queue, &current, quantum).preempt);
    assert(queue.insert(current, RealtimeEnqueue::resume));
    assert(queue.take() == &urgent);
    assert(queue.take() == &current);
    assert(realtime_decision(queue, &current, quantum).after_ns == 60);
    assert(current.charge(60, quantum));
    assert(realtime_decision(queue, &current, quantum).preempt);
    current.renew();
    assert(queue.insert(current));
    assert(queue.take() == &peer && queue.take() == &current && !queue.take());

    assert(queue.insert(peer) && queue.insert(current) && queue.insert(urgent));
    assert(queue.change(peer, RealtimePolicy::fifo, 63, RealtimeChange::priority_only));
    assert(!queue.change(urgent, RealtimePolicy::round_robin, 63, RealtimeChange::priority_only));
    assert(queue.highest() == 64);
    assert(queue.change(urgent, RealtimePolicy::fifo, 63, RealtimeChange::priority_only));
    assert(queue.take() == &urgent && queue.first() == &peer);
    assert(queue.change(current, RealtimePolicy::round_robin, 64, RealtimeChange::priority_only));
    assert(queue.change(peer, RealtimePolicy::fifo, 64, RealtimeChange::priority_only));
    assert(queue.first() == &current);
    assert(queue.change(current, RealtimePolicy::round_robin, 64,
                        RealtimeChange::policy_and_priority));
    assert(queue.take() == &peer && queue.take() == &current);
    assert(queue.insert(peer) && queue.insert(current));
    assert(queue.change(peer, RealtimePolicy::round_robin, 64, RealtimeChange::effective));
    assert(queue.first() == &peer && peer.rotation_after(quantum) == quantum);
    assert(queue.take() == &peer && queue.take() == &current);

    // Capacity is independent of the number of priority bands. Exercise
    // arbitrary removal, head and tail insertion, and both bitmap words.
    std::array<RealtimeEntity, 1280> burst;
    for (unsigned i = 0; i < burst.size(); ++i) {
        assert(burst[i].configure(RealtimePolicy::fifo, 1 + i % 99));
        assert(queue.insert(burst[i]));
    }
    for (unsigned i = 0; i < burst.size(); i += 3)
        assert(queue.remove(burst[i]));
    for (unsigned priority = 99; priority; --priority)
        for (unsigned i = priority - 1; i < burst.size(); i += 99)
            if (i % 3) {
                assert(queue.highest() == priority);
                assert(queue.take() == &burst[i]);
            }
    assert(!queue.highest() && !queue.first());
    puts("realtime policy: ordering, quantum, bandwidth and growth passed");
}
