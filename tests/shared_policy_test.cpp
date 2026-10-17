#include <kernel/shared_policy.hpp>
#include <cassert>
#include <cstdio>
#include <memory>
#include <random>
using namespace kernel::sched;

void ownership() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(3));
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
    assert(destination->configure(4));
    assert(p->extract(*second, 100000));
    assert(destination->admit(*second, 100000, 4));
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
    assert(p->configure(3));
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

void interleaved_slots() {
    auto p = std::make_unique<SharedPolicy>();
    assert(p->configure(15));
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

int main() {
    ownership();
    sole_runner();
    weighted_service();
    interleaved_slots();
    puts(
        "Shared policy: coherent charging, exclusive/off-stack claims, debt, migration, weighted service and interleavings passed");
}
