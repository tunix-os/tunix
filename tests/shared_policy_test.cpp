// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/shared_policy.hpp>
#include <cassert>
#include <cstdio>
#include <memory>
#include <random>
using namespace kernel::sched;

void ownership() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(2));
    SharedTask a, b, c;
    assert(a.initialize(1, 1, 1000) && b.initialize(2, 1, 1000) && c.initialize(3, 1, 1000));
    assert(p->admit(a, 0, 3) && p->admit(b, 0, 1) && p->admit(c, 0, 3));
    SharedTask *first, *second;
    assert(p->begin(0, 0, 50, first) && first);
    assert(!p->extract(*first, 0));
    assert(!p->begin(0, 0, 50, second));
    assert(p->begin(1, 0, 50, second) && second && first != second);
    SharedDecision decision;
    assert(p->observe(0, 100, decision, 50));
    // A remote desired assignment cannot release a live stack or its charge.
    const auto lag = first->lag();
    assert(p->observe(1, 120, decision, 50));
    assert(first->lag() == lag + __int128(20) * (first->rate() - __int128(SharedPolicy::scale)));
    assert(!p->extract(*first, 120));
    assert(p->stop(0, 120, SharedStop::ready));
    assert(first->state() == SharedState::pending);
    SharedTask* out;
    assert(p->begin(0, 120, 50, out) && out != first);
    if (out)
        assert(p->stop(0, 120, SharedStop::ready));
    assert(p->publish(*first, 120, first->allowed()));
    assert(p->stop(1, 120, SharedStop::blocked));
    const auto debt = second->lag();
    const auto remaining = second->remaining();
    assert(p->observe(0, 100000, decision, 50));
    assert(second->lag() == debt && second->remaining() == remaining && debt <= 0);
    assert(p->publish(*second, 100000, second->allowed()));
    auto destination = std::make_unique<SharedPolicy>();
    assert(destination->configure(1));
    assert(p->extract(*second, 100000));
    assert(destination->admit(*second, 100000, 1));
    assert(second->lag() == debt && second->remaining() == remaining);
    assert(!p->observe(0, 99999, decision, 50));
}

void sole_runner() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(1));
    SharedTask a;
    assert(a.initialize(1, 1024, 1000) && p->admit(a, 0, 1));
    SharedTask* current;
    SharedDecision next;
    assert(p->begin(0, 0, 50, current) && current == &a);
    assert(p->observe(0, 1000003, next, 50));
    assert(!next.preempt && next.after_ns == UINT64_MAX && a.lag() == 0 && a.remaining() == 997);
    const auto old_lag = a.lag();
    assert(!p->observe(0, UINT64_MAX, next, 50) || a.lag() == old_lag);
    // A sole rate-one runner can account the full u64 interval without debt.
}

void weighted_service() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(2));
    SharedTask tasks[3];
    const unsigned weights[] = {1, 2, 5};
    for (unsigned i = 0; i < 3; ++i)
        assert(tasks[i].initialize(i + 1, weights[i], 1000) && p->admit(tasks[i], 0, 3));
    uint64_t service[3]{};
    uint64_t now = 0;
    for (unsigned step = 0; step < 10000; ++step) {
        SharedTask* running[2]{};
        for (unsigned cpu = 0; cpu < 2; ++cpu) {
            assert(p->begin(cpu, now, 0, running[cpu]));
            assert(running[cpu]);
            service[running[cpu]->identity() - 1] += 50;
        }
        now += 50;
        for (unsigned cpu = 0; cpu < 2; ++cpu)
            assert(p->stop(cpu, now, SharedStop::ready));
        for (auto* t : running)
            assert(p->publish(*t, now, 3));
        for (auto& t : tasks)
            assert(t.lag() > -__int128(3000) * SharedPolicy::scale &&
                   t.lag() < __int128(3000) * SharedPolicy::scale);
    }
    assert(service[0] + service[1] + service[2] == now * 2);
    assert(service[2] >= now - 3000);
    assert(service[0] > now / 3 - 3000 && service[0] < now / 3 + 3000);
    assert(service[1] > 2 * now / 3 - 3000 && service[1] < 2 * now / 3 + 3000);
}

void event_selection() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(1));
    SharedTask a, b;
    assert(a.initialize(1, 1024, 5000000) && b.initialize(2, 1024, 5000000));
    assert(p->admit(a, 0, 1) && p->admit(b, 0, 1));
    SharedTask* running;
    SharedDecision next;
    assert(p->begin(0, 0, 50000, running) && running == &a);
    assert(p->observe(0, 0, next, 50000));
    assert(!next.preempt && next.after_ns == 5000000);
    // A shorter-deadline arrival still gets a bounded event during protection.
    SharedTask urgent;
    assert(urgent.initialize(3, 1024, 1000) && p->admit(urgent, 100, 1));
    assert(p->observe(0, 100, next, 50000));
    assert(!next.preempt && next.after_ns == 49900);
    assert(p->observe(0, 50000, next, 50000) && next.preempt);
}

void interleaved_slots() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(4));
    SharedTask tasks[16];
    for (unsigned i = 0; i < 16; ++i)
        assert(tasks[i].initialize(i + 1, i + 1, 1000) && p->admit(tasks[i], 0, 15));
    SharedTask* slots[4]{};
    std::mt19937 rng(713);
    uint64_t now = 0;
    for (unsigned step = 0; step < 30000; ++step) {
        now += rng() % 100;
        const auto cpu = rng() % 4;
        SharedDecision next;
        assert(p->observe(cpu, now, next, 50));
        if (slots[cpu] && (next.preempt || rng() % 5 == 0)) {
            auto* t = slots[cpu];
            assert(p->stop(cpu, now, rng() % 4 ? SharedStop::ready : SharedStop::blocked));
            slots[cpu] = nullptr;
            // Leave pending/blocked membership across other CPUs' observations.
            assert(t->state() != SharedState::running);
        }
        auto& t = tasks[rng() % 16];
        if (t.state() == SharedState::pending || t.state() == SharedState::sleeping)
            assert(p->publish(t, now, 1ull << (rng() % 4)));
        else if (t.state() == SharedState::ready)
            assert(p->affinity(t, now, 15));
        if (!slots[cpu])
            assert(p->begin(cpu, now, 50, slots[cpu]));
        for (unsigned a = 0; a < 4; ++a)
            if (slots[a]) {
                assert(slots[a]->state() == SharedState::running && slots[a]->cpu() == a);
                for (unsigned b = a + 1; b < 4; ++b)
                    assert(slots[a] != slots[b]);
            }
    }
}

void affinity_notifications() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(2));
    SharedTask tasks[3];
    for (unsigned i = 0; i < 3; ++i)
        assert(tasks[i].initialize(i + 1, 1024, 5000000) && p->admit(tasks[i], 0, 3));
    SharedTask* slots[2];
    assert(p->begin(0, 0, 50000, slots[0]) && slots[0]);
    assert(p->begin(1, 0, 50000, slots[1]) && slots[1]);
    for (auto& t : tasks) {
        if (t.state() != SharedState::ready)
            continue;
        const auto rate = t.rate();
        p->notifications();
        assert(p->affinity(t, 1, 1) && t.rate() == rate);
        assert((p->notifications() & 3) == 3);
    }
}

void dispatch_commitment() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(2));
    SharedTask a, b, waiter, arrival;
    assert(a.initialize(1, 1024, 5000000) && p->admit(a, 0, 1));
    assert(b.initialize(2, 1024, 5000000) && p->admit(b, 0, 2));
    SharedTask* out;
    assert(p->begin(0, 0, 0, out) && out == &a);
    assert(p->begin(1, 0, 0, out) && out == &b);
    assert(waiter.initialize(3, 1024, 1000) && p->admit(waiter, 1, 1));
    SharedDecision next;
    assert(p->observe(0, 1, next, 50) && next.preempt);
    // CPU 0 has accepted the handoff but still owns a live stack. Subsequent
    // higher-priority arrivals and affinity churn cannot redirect its waiter.
    assert(arrival.initialize(4, 65536, 1) && p->admit(arrival, 1, 3));
    for (unsigned i = 0; i < 100; ++i) {
        assert(p->affinity(arrival, 1, i % 2 ? 1 : 3));
        assert(p->observe(1, 1, next, 50));
    }
    assert(p->stop(0, 1, SharedStop::ready));
    assert(p->begin(0, 1, 50, out) && out == &waiter);
    // The commitment ends on dispatch: a later preemption can select arrival.
    assert(p->observe(0, 51, next, 50) && next.preempt);
    // A committed task whose affinity excludes the destination must release it.
    assert(p->affinity(arrival, 51, 2));
    assert(p->stop(0, 51, SharedStop::ready));
    assert(p->publish(a, 51, 1));
    assert(p->begin(0, 51, 50, out) && out == &a);
    assert(p->extract(arrival, 51));
}

void full_admission() {
    constexpr unsigned capacity = 257;
    auto p = std::make_unique<SharedPolicy>();
    SharedRates::Workspace scratch;
    assert(scratch.prepare(32, capacity));
    p->provide(scratch);
    assert(p->configure(32));
    SharedTask tasks[capacity], overflow;
    for (unsigned i = 0; i < capacity; ++i)
        assert(tasks[i].initialize(i + 1, 1024, 5000000) && p->admit(tasks[i], 0, UINT32_MAX));
    assert(overflow.initialize(capacity + 1, 1024, 5000000) && !p->admit(overflow, 0, UINT32_MAX));
    bool selected[capacity]{};
    for (unsigned cpu = 0; cpu < 32; ++cpu) {
        SharedTask* t;
        assert(p->begin(cpu, 0, 50000, t) && t);
        assert(!selected[t->identity() - 1]);
        selected[t->identity() - 1] = true;
    }
    for (unsigned cpu = 0; cpu < 32; ++cpu)
        assert(p->stop(cpu, 100000, SharedStop::ready));
    for (auto& t : tasks)
        assert(p->extract(t, 100000));
    assert(!p->owned());
}

void wide_domain() {
    constexpr unsigned cpus = 72;
    auto policy = std::make_unique<SharedPolicy>();
    SharedRates::Workspace workspace;
    assert(workspace.prepare(cpus, cpus));
    policy->provide(workspace);
    assert(policy->configure(cpus));
    SharedTask flex, restricted;
    const uint64_t both[] = {1, uint64_t(1) << (70 - 64)};
    const uint64_t low[] = {1, 0};
    assert(flex.initialize(1, 1024, 1000, cpus));
    assert(restricted.initialize(2, 1024, 1000, cpus));
    assert(policy->admit(flex, 0, {both, 2}));
    assert(policy->admit(restricted, 0, {low, 2}));
    assert(policy->claimable(70) && policy->take_notification(70));
    SharedTask* selected;
    assert(policy->begin(70, 0, 0, selected) && selected == &flex);
    assert(policy->begin(0, 0, 0, selected) && selected == &restricted);
    assert(!policy->begin(72, 0, 0, selected));
    SharedDecision event;
    const uint64_t high[] = {0, uint64_t(1) << (71 - 64)};
    assert(policy->affinity(flex, 100, {high, 2}));
    assert(policy->observe(70, 100, event, 50) && event.preempt);
    assert(policy->stop(70, 100, SharedStop::ready));
    assert(policy->publish(flex, 100, {high, 2}));
    assert(policy->begin(71, 100, 0, selected) && selected == &flex);
    assert(policy->stop(71, 100, SharedStop::retired));
    assert(policy->stop(0, 100, SharedStop::retired));
    assert(!policy->owned());
}

int main() {
    ownership();
    sole_runner();
    weighted_service();
    event_selection();
    interleaved_slots();
    full_admission();
    affinity_notifications();
    dispatch_commitment();
    wide_domain();
    puts(
        "Shared policy: coherent charging, exclusive/off-stack claims, debt, migration, weighted service and interleavings passed");
}
