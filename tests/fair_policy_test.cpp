// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_policy.hpp>
#include <cassert>
#include <cstdio>
#include <random>
#include <array>
#include <algorithm>
#include <iostream>
#include <string>
#include <cstring>

using namespace kernel::sched;

void audit(FairPolicy& policy, const std::array<FairTask, 16>& tasks) {
    size_t owned = 0, ready = 0, delayed = 0, accounted = 0, running = 0;
    for (const auto& t : tasks) {
        if (t.owner() != &policy)
            continue;
        ++owned;
        ready += t.state() == FairState::ready;
        delayed += t.state() == FairState::delayed;
        accounted += t.account().attached();
        if (t.state() == FairState::running) {
            ++running;
            assert(policy.current() == &t);
        }
        assert((t.state() == FairState::sleeping) == !t.account().attached());
        if (t.state() == FairState::delayed)
            assert(t.account().runtime() > policy.virtual_time());
    }
    assert(owned == policy.owned() && ready == policy.ready() && delayed == policy.delayed());
    assert(accounted == policy.accounted() && running == (policy.current() ? 1u : 0u));
}

FairTask* linear_ready(const FairPolicy& policy, const std::array<FairTask, 16>& tasks) {
    const FairTask* best = nullptr;
    for (const auto& t : tasks) {
        if (t.owner() != &policy || t.state() != FairState::ready ||
            t.account().runtime() > policy.virtual_time())
            continue;
        if (!best || t.account().deadline() < best->account().deadline() ||
            (t.account().deadline() == best->account().deadline() &&
             t.identity() < best->identity()))
            best = &t;
    }
    return const_cast<FairTask*>(best);
}

void lifecycle() {
    FairPolicy policy, wrong;
    FairTask a, b;
    assert(a.initialize(1, 1024, 1000) && b.initialize(2, 1024, 1000));
    assert(policy.admit(a, 0) && policy.admit(b, 0));
    assert(!wrong.admit(a, 0) && !a.initialize(3, 1, 1));
    FairTask* chosen = nullptr;
    assert(policy.begin(0, chosen) && chosen == &a);
    assert(!policy.begin(0, chosen) && !policy.retire(a, 0));
    int64_t lag;
    assert(!policy.extract(a, 0, lag) && !policy.wake(a, 0));
    assert(policy.stop(250, FairStop::blocked));
    assert(a.state() == FairState::delayed && policy.delayed() == 1);
    assert(policy.lag(a, lag) && lag < 0);
    const auto debt = lag;
    const auto budget = a.account().remaining();
    assert(policy.wake(a, 250));
    assert(policy.lag(a, lag) && lag == debt && a.account().remaining() == budget);
    assert(policy.begin(250, chosen) && chosen == &b);
    assert(policy.stop(500, FairStop::ready));
    assert(policy.begin(500, chosen) && chosen == &a);
    assert(policy.stop(750, FairStop::blocked));
    assert(policy.begin(750, chosen) && chosen == &b);
    FairDecision decision;
    assert(policy.observe(1001, decision));
    assert(a.state() == FairState::sleeping && policy.delayed() == 0);
    assert(a.owner() == &policy && policy.owned() == 2 && policy.accounted() == 1);
    assert(decision.after_ns == UINT64_MAX && !decision.preempt);
    assert(policy.reweight(a, 1001, 7) && policy.request_length(a, 1001, 2000));
    assert(a.account().remaining() == 500 && a.account().request() == 2000);
    assert(policy.wake(a, 1001));
    assert(policy.observe(1001, decision) && decision.after_ns != UINT64_MAX);
    assert(policy.stop(1001, FairStop::retired));
    assert(!b.owner() && b.state() == FairState::detached);
    assert(policy.retire(a, 1001) && policy.owned() == 0 && policy.accounted() == 0);
    assert(!policy.retire(a, 1001));
}

void remote_arrival_and_sole_runner() {
    FairPolicy policy;
    FairTask a, b;
    assert(a.initialize(1, 7, 1000) && b.initialize(2, 7, 1000));
    assert(policy.admit(a, 0));
    FairTask* current;
    assert(policy.begin(0, current));
    FairDecision decision;
    assert(policy.observe(0, decision) && decision.after_ns == UINT64_MAX);
    // The arrival must charge the previous sole runner before adding weight.
    assert(policy.admit(b, 550));
    assert(a.account().remaining() == 450);
    int64_t lag;
    assert(policy.lag(b, lag) && lag == 0);
    assert(policy.observe(550, decision) && decision.after_ns == 450);
    const auto before = a.account().remaining();
    assert(!policy.observe(549, decision) && a.account().remaining() == before);
    assert(policy.stop(550, FairStop::retired));
    assert(policy.begin(550, current) && current == &b);
    assert(policy.observe(UINT64_MAX, decision) && decision.after_ns == UINT64_MAX);
    assert(policy.stop(UINT64_MAX, FairStop::retired));

    FairPolicy failed_arrival;
    assert(a.initialize(1, 1, 1000) && b.initialize(2, 1, 1000));
    assert(failed_arrival.admit(a, 0) && failed_arrival.begin(0, current));
    assert(!failed_arrival.admit(b, 100, INT64_MAX));
    assert(!b.owner() && a.account().remaining() == 900);
    assert(failed_arrival.observe(100, decision) && a.account().remaining() == 900);
    assert(failed_arrival.observe(200, decision) && a.account().remaining() == 800);
    assert(failed_arrival.stop(200, FairStop::retired));
}

void running_class_change() {
    FairPolicy policy;
    FairTask runner, peer;
    assert(runner.initialize(1, 1024, 1000) && peer.initialize(2, 1024, 1000));
    assert(policy.admit(runner, 0) && policy.admit(peer, 0));
    FairTask* current;
    assert(policy.begin(0, current) && current == &runner);
    int64_t lag = 0;
    assert(!policy.detach_current(peer, 200, lag) && policy.current() == &runner);
    assert(policy.detach_current(runner, 200, lag) && lag < 0);
    assert(!policy.current() && !runner.owner() && runner.account().remaining() == 800);
    assert(policy.accounted() == 1 && policy.ready() == 1);

    assert(policy.admit(runner, 500, lag));
    int64_t restored = 0;
    assert(policy.lag(runner, restored) && restored == lag);
    assert(runner.account().remaining() == 800 && policy.accounted() == 2);
    assert(policy.begin(500, current) && current == &peer);
    assert(policy.stop(500, FairStop::retired) && policy.retire(runner, 500));
}

void migration_and_failure() {
    FairPolicy source, destination;
    FairTask a, b, peer;
    assert(a.initialize(1, 7, 1000) && b.initialize(2, 7, 1000) && peer.initialize(3, 13, 1000));
    assert(source.admit(a, 0) && source.admit(b, 0) && destination.admit(peer, 0));
    FairTask* running;
    assert(source.begin(0, running) && source.stop(100, FairStop::ready));
    const auto budget = a.account().remaining();
    const auto carry = a.account().remainder();
    int64_t lag, after;
    assert(source.extract(a, 100, lag) && !a.owner() && !a.account().attached());
    assert(!destination.admit(a, 100, INT64_MAX));
    assert(!a.owner() && a.account().remaining() == budget && a.account().remainder() == carry);
    assert(destination.admit(a, 100, lag));
    assert(destination.lag(a, after) && after <= lag && lag - after <= a.account().weight() + 1);
    assert(a.account().remaining() == budget && a.account().remainder() == carry);
    assert(!source.wake(a, 100) && !source.retire(a, 100));
    assert(destination.retire(a, 100) && destination.retire(peer, 100) && source.retire(b, 100));
}

void extract_sleepers() {
    FairPolicy policy;
    FairTask a, b;
    assert(a.initialize(1, 1024, 1000) && b.initialize(2, 1024, 1000));
    assert(policy.admit(a, 0) && policy.admit(b, 0));
    FairTask* running;
    assert(policy.begin(0, running) && running == &a);
    assert(policy.stop(250, FairStop::blocked) && a.state() == FairState::delayed);
    int64_t debt, saved;
    assert(policy.lag(a, debt) && debt < 0);
    assert(policy.extract(a, 250, saved) && saved == debt && !a.owner());
    assert(policy.admit(a, 250, saved));
    assert(policy.begin(250, running) && running == &b);
    assert(policy.stop(500, FairStop::ready));
    assert(policy.begin(500, running) && running == &a);
    assert(policy.stop(750, FairStop::blocked) && a.state() == FairState::delayed);
    assert(policy.begin(750, running) && running == &b);
    assert(policy.extract(a, 1500, saved) && saved == 0 && !a.owner());
    assert(policy.stop(1500, FairStop::retired));
}

void weighted_service() {
    FairPolicy policy;
    FairTask tasks[3];
    uint64_t service[3]{};
    const uint32_t weights[3] = {1, 2, 7};
    for (unsigned i = 0; i < 3; ++i) {
        assert(tasks[i].initialize(i + 1, weights[i], 1000));
        assert(policy.admit(tasks[i], 0));
    }
    uint64_t now = 0;
    while (now < 1000000) {
        FairTask* current;
        assert(policy.begin(now, current) && current);
        FairDecision decision;
        assert(policy.observe(now, decision) && !decision.preempt && decision.after_ns);
        const auto elapsed = std::min(decision.after_ns, 1000000 - now);
        service[current->identity() - 1] += elapsed;
        now += elapsed;
        assert(policy.stop(now, FairStop::ready));
    }
    for (unsigned i = 0; i < 3; ++i) {
        const auto ideal = uint64_t(weights[i]) * 100000;
        assert(service[i] + 1000 >= ideal && service[i] <= ideal + 1000);
        assert(policy.retire(tasks[i], now));
    }
}

void protected_dispatch() {
    FairPolicy policy;
    FairTask a, b;
    assert(a.initialize(1, 1024, 1000) && b.initialize(2, 1024, 1000));
    assert(policy.admit(a, 0) && policy.admit(b, 0));
    FairTask* running;
    assert(!policy.begin(0, running, FairAccount::maximum_request + 1));
    assert(policy.begin(0, running, 50) && running == &a);
    FairDecision decision;
    // Do not turn protection into an extra timer when the next event is later.
    assert(policy.observe(0, decision) && decision.after_ns == 1000);
    policy.trace_wake(b);
    for (uint64_t now = 1; now < 50; ++now) {
        assert(policy.observe(now, decision) && !decision.preempt);
        assert(decision.candidate == &a && decision.after_ns == 50 - now);
        assert(a.account().remaining() == 1000 - now);
    }
    assert(b.wake_decision_ns == 1 && b.wake_decision == WakeDecision::protected_dispatch);
    policy.trace_wake(b);
    assert(policy.observe(50, decision) && decision.preempt && decision.candidate == &b);
    assert(b.wake_decision_ns == 50 && b.wake_decision == WakeDecision::selected);
    assert(policy.stop(50, FairStop::ready));
    // Yield did not erase debt or renew the physical request.
    assert(a.account().remaining() == 950);
    policy.trace_wake(b);
    assert(policy.begin(50, running, 50) && running == &b);
    assert(b.wake_decision_ns == 50 && b.wake_decision == WakeDecision::idle);
    policy.trace_wake(a);
    policy.trace_realtime(52);
    assert(a.wake_decision_ns == 52 && a.wake_decision == WakeDecision::realtime);
    assert(policy.stop(60, FairStop::retired));
    assert(policy.begin(60, running, 50) && running == &a);
    assert(policy.observe(61, decision) && decision.after_ns == UINT64_MAX);
    assert(policy.observe(10000, decision) && decision.after_ns == UINT64_MAX);
    assert(policy.stop(10000, FairStop::retired));

    FairPolicy tiny;
    assert(a.initialize(1, 1024, 20) && b.initialize(2, 1024, 20));
    assert(tiny.admit(a, 0) && tiny.admit(b, 0));
    assert(tiny.begin(0, running, 50));
    assert(tiny.observe(1, decision) && !decision.preempt && decision.after_ns == 19);
    // Late delivery may overshoot several requests; protection must not renew.
    assert(tiny.observe(71, decision) && decision.preempt);
    assert(a.account().remaining() == 9);
    assert(tiny.stop(71, FairStop::retired) && tiny.retire(b, 71));
}

void expedited_wakeup() {
    WakeSource source;
    source.bind(1);
    FairPolicy policy;
    FairTask compute, input;
    FairTask* running;
    FairDecision decision;
    assert(compute.initialize(1, 1024, 250000));
    assert(input.initialize(2, 1024, 5000000));
    assert(policy.admit(compute, 0));
    assert(policy.begin(0, running, 50000) && running == &compute);
    assert(policy.admit(input, 1000));
    assert(policy.observe(1000, decision) && !decision.preempt);
    policy.expedite(input, {{&source, 1}, 1000000});
    assert(policy.observe(1000, decision) && decision.preempt && decision.candidate == &input);
    assert(policy.stop(1000, FairStop::ready));
    assert(policy.begin(1000, running) && running == &input);
    const auto end = 1000 + FairPolicy::expedited_dispatch_ns;
    assert(policy.observe(end - 1, decision) && !decision.preempt && decision.after_ns == 1);
    assert(policy.observe(end, decision) && decision.preempt && decision.candidate == &compute);
    assert(input.account().remaining() == 5000000 - FairPolicy::expedited_dispatch_ns);
    assert(policy.stop(end, FairStop::ready));

    // An expired admission must not reorder the ready queue at dispatch.
    policy.expedite(input, {{&source, 1}, end + 1});
    assert(policy.begin(end + 1, running) && running == &compute);
    policy.expedite(input, {{&source, 1}, end + 1000000});
    // Even a live reservation cannot run the input worker while it owes service.
    assert(policy.observe(end + 1, decision) && decision.candidate == &compute &&
           !decision.preempt);
    assert(policy.retire(input, end + 1));
    assert(policy.observe(end + 1, decision) && decision.candidate == &compute);
    assert(policy.stop(end + 1, FairStop::retired));

    FairPolicy imminent;
    FairTask runner, waiter;
    assert(runner.initialize(3, 1024, 300000) && waiter.initialize(4, 1024, 200000));
    assert(imminent.admit(runner, 0) && imminent.begin(0, running, 50000) && running == &runner);
    assert(imminent.admit(waiter, 1000));
    imminent.expedite(waiter, {{&source, 1}, 1000000});
    assert(imminent.observe(1000, decision) && !decision.preempt && decision.after_ns == 49000);
    assert(imminent.observe(50000, decision) && decision.preempt && decision.candidate == &waiter);
    assert(imminent.stop(50000, FairStop::retired));
    assert(imminent.retire(waiter, 50000));
}

void wake_admission() {
    WakeSource input, device;
    input.bind(1);
    device.bind(2);
    const auto expiry = input.admit(1, 1);
    assert(expiry == 1 + WakeSource::lifetime_ns);
    for (uint64_t now = 2; now < 2000001; now += 97)
        assert(!input.admit(1, now));
    input.bind(0);
    assert((!WakeTicket{{&input, 1}, expiry}.live(2)));
    input.bind(3);
    assert(!input.admit(1, 2000001) && !input.admit(3, 2000000));
    assert(input.admit(3, 2000001));

    FairPolicy policy;
    FairTask normal, first, second;
    FairTask* chosen;
    assert(normal.initialize(1, 1024, 100000));
    assert(first.initialize(2, 1024, 200000));
    assert(second.initialize(3, 1024, 300000));
    assert(policy.admit(normal, 0) && policy.admit(first, 0) && policy.admit(second, 0));
    assert(policy.expedite(first, {{&input, 3}, 900000}));
    assert(!policy.expedite(second, {{&device, 2}, 900000}));
    assert(policy.begin(1, chosen) && chosen == &first);
    assert(policy.stop(1, FairStop::retired));

    // Another source cannot spend a second preference in this CPU interval.
    assert(!policy.expedite(second, {{&device, 2}, 900000}));
    assert(policy.begin(2, chosen) && chosen == &normal);
    assert(policy.stop(2, FairStop::ready));

    FairDecision decision;
    assert(policy.observe(1000001, decision));
    assert(policy.expedite(second, {{&device, 2}, 2000000}));
    device.bind(0);
    assert(policy.begin(1000002, chosen) && chosen == &normal);
    assert(policy.stop(1000002, FairStop::retired));
    assert(policy.retire(second, 1000002));
}

void protected_arrival_storm() {
    FairPolicy policy;
    FairTask runner, newcomer;
    assert(runner.initialize(1, 1024, 1000) && newcomer.initialize(2, 1024, 10));
    assert(policy.admit(runner, 0));
    FairTask* selected;
    assert(policy.begin(0, selected, 50) && selected == &runner);
    FairDecision decision;
    for (uint64_t now = 1; now < 50; ++now) {
        // A newly eligible shorter request would preempt without protection.
        // Repeated membership changes must not push the absolute event later.
        assert(policy.admit(newcomer, now));
        assert(policy.observe(now, decision) && !decision.preempt);
        assert(decision.candidate == &runner && decision.after_ns == 50 - now);
        if (now < 49)
            assert(policy.retire(newcomer, now));
    }
    assert(runner.account().remaining() == 951);
    assert(policy.observe(50, decision) && decision.preempt && decision.candidate == &newcomer);
    assert(policy.stop(50, FairStop::retired) && policy.retire(newcomer, 50));
}

void protected_weighted_service() {
    FairPolicy policy;
    FairTask tasks[3];
    uint64_t service[3]{};
    const uint32_t weights[3] = {1, 2, 7};
    for (unsigned i = 0; i < 3; ++i) {
        assert(tasks[i].initialize(i + 1, weights[i], 1000));
        assert(policy.admit(tasks[i], 0));
    }
    FairTask* running;
    assert(policy.begin(0, running, 50));
    // Frequent external observations exercise ineligibility between policy
    // events. Deliberately late observations also exercise timer overshoot.
    for (uint64_t now = 1; now <= 1000000; ++now) {
        ++service[running->identity() - 1];
        if (now % 7 && now % 103)
            continue;
        FairDecision decision;
        assert(policy.observe(now, decision));
        if (decision.preempt || now % 103 == 0) {
            assert(policy.stop(now, FairStop::ready));
            assert(policy.begin(now, running, 50));
        }
    }
    assert(policy.stop(1000000, FairStop::ready));
    for (unsigned i = 0; i < 3; ++i) {
        const auto ideal = uint64_t(weights[i]) * 100000;
        assert(service[i] + 1100 >= ideal && service[i] <= ideal + 1100);
        assert(policy.retire(tasks[i], 1000000));
    }
}

void retirement_reclamation() {
    // Actually free each state under ASan, then continue touching both indexes
    // and the accounting membership chain. Retired objects must be unreachable.
    FairPolicy policy;
    uint64_t now = 0;
    for (unsigned iteration = 0; iteration < 500; ++iteration) {
        auto* a = new FairTask;
        auto* b = new FairTask;
        assert(a->initialize(1, 1, 1000) && b->initialize(2, 1, 1000));
        assert(policy.admit(*a, now) && policy.admit(*b, now));
        FairTask* chosen;
        assert(policy.begin(now, chosen) && chosen == a);
        now += 100;
        assert(policy.stop(now, FairStop::blocked) && a->state() == FairState::delayed);
        if (iteration % 2) {
            assert(policy.begin(now, chosen) && chosen == b);
            now += 200;
            FairDecision decision;
            assert(policy.observe(now, decision) && a->state() == FairState::sleeping);
        }
        assert(policy.retire(*a, now));
        delete a;
        assert(policy.rebase());
        if (!policy.current())
            assert(policy.begin(now, chosen) && chosen == b);
        ++now;
        assert(policy.stop(now, FairStop::retired));
        delete b;
        FairDecision decision;
        assert(policy.observe(now, decision) && !decision.candidate && policy.accounted() == 0);
        assert(policy.owned() == 0);
    }
}

static uint64_t next_request;
static bool renewal_short;
static tunix_latency_hint renewal_hint;

void renewal() {
    FairPolicy policy{[](bool short_burst, tunix_latency_hint hint) {
        renewal_short = short_burst;
        renewal_hint = hint;
        return next_request;
    }};
    FairTask task;
    FairTask* selected;
    assert(task.initialize(1, 1024, 1000) && policy.admit(task, 0));
    assert(policy.begin(0, selected) && selected == &task);
    next_request = 500;
    assert(policy.stop(700, FairStop::blocked));
    assert(task.account().remaining() == 300 && task.account().request() == 1000);
    assert(policy.wake(task, 1400) && policy.begin(1400, selected));
    assert(policy.stop(1700, FairStop::ready));
    assert(renewal_short && task.account().remaining() == 500);
    next_request = 250;
    assert(policy.begin(1700, selected) && policy.stop(2830, FairStop::ready));
    assert(task.account().remaining() == 120 && task.account().request() == 250);
    assert(policy.begin(2830, selected) && policy.stop(2000000, FairStop::retired));
    assert(!renewal_short);
}

void short_wake_admission() {
    for (const auto stop : {FairStop::ready, FairStop::blocked}) {
        for (const uint64_t sleep : {0, 699, 700}) {
            FairPolicy policy{[](bool short_burst, tunix_latency_hint hint) -> uint64_t {
                renewal_short = short_burst;
                renewal_hint = hint;
                return 500;
            }};
            FairTask task;
            FairTask* selected;
            assert(task.initialize(1, 1024, 1000) && policy.admit(task, 0));
            assert(policy.begin(0, selected) && selected == &task);
            assert(policy.set_latency(task, 400, TU_LATENCY_BATCH));
            assert(task.account().remaining() == 600 && task.account().weight() == 1024);
            assert(policy.stop(700, stop));
            if (stop == FairStop::blocked)
                assert(policy.wake(task, 700 + sleep));
            assert(policy.begin(700 + sleep, selected) && selected == &task);
            assert(policy.stop(1000 + sleep, FairStop::ready));
            assert(renewal_hint == TU_LATENCY_BATCH);
            assert(renewal_short == (stop == FairStop::blocked && sleep >= 700));
            assert(task.account().remaining() == 500);
            assert(policy.retire(task, 1000 + sleep));
        }
    }
}

void randomized_transitions() {
    FairPolicy policies[2];
    std::array<FairTask, 16> tasks;
    std::mt19937_64 random(0x71ee);
    for (unsigned i = 0; i < tasks.size(); ++i) {
        assert(tasks[i].initialize(i + 1, 1 + random() % FairAccount::maximum_weight,
                                   1000 + random() % 1000));
        assert(policies[i % 2].admit(tasks[i], 0));
    }
    uint64_t now = 0;
    for (unsigned step = 0; step < 30000; ++step) {
        now += random() % 100;
        for (auto& policy : policies) {
            FairDecision decision;
            assert(policy.observe(now, decision));
            auto* expected = linear_ready(policy, tasks);
            if (!policy.current()) {
                assert(decision.candidate == expected);
                FairTask* chosen;
                assert(policy.begin(now, chosen, random() % 200) && chosen == expected);
            } else if (decision.preempt) {
                assert(decision.candidate == expected && decision.after_ns == 0);
            }
        }
        auto& t = tasks[random() % tasks.size()];
        auto& policy = *const_cast<FairPolicy*>(t.owner());
        switch (random() % 6) {
        case 0:
            if (t.state() == FairState::running)
                assert(policy.stop(now, random() % 2 ? FairStop::ready : FairStop::blocked));
            else if (t.state() == FairState::sleeping || t.state() == FairState::delayed)
                assert(policy.wake(t, now));
            break;
        case 1:
            assert(policy.reweight(t, now, 1 + random() % FairAccount::maximum_weight));
            break;
        case 2:
            assert(policy.request_length(t, now, 1 + random() % 2000));
            break;
        case 3:
            assert(policy.rebase());
            break;
        case 4:
            if (t.state() == FairState::ready) {
                auto& destination = &policy == &policies[0] ? policies[1] : policies[0];
                int64_t lag;
                assert(policy.extract(t, now, lag) && destination.admit(t, now, lag));
            }
            break;
        case 5:
            if (t.state() != FairState::running) {
                assert(policy.retire(t, now));
                assert(
                    t.initialize(t.identity(), 1 + random() % FairAccount::maximum_weight, 1000));
                assert(policy.admit(t, now));
            }
            break;
        }
        for (auto& p : policies)
            audit(p, tasks);
    }
    for (auto& policy : policies) {
        if (policy.current())
            assert(policy.stop(now, FairStop::retired));
        for (auto& t : tasks)
            if (t.owner() == &policy)
                assert(policy.retire(t, now));
        assert(policy.owned() == 0 && policy.accounted() == 0);
    }
}

int oracle() {
    FairPolicy policy;
    FairTask tasks[2];
    assert(tasks[0].initialize(1, 1, 1000) && tasks[1].initialize(2, 1, 2000));
    assert(policy.admit(tasks[0], 0) && policy.admit(tasks[1], 0));
    uint64_t now = 0;
    std::string command;
    while (std::cin >> command) {
        if (command == "observe") {
            FairDecision decision;
            if (!(std::cin >> now) || !policy.observe(now, decision))
                return 2;
            std::cout << "pick " << (decision.candidate ? decision.candidate->identity() : 0)
                      << '\n';
            for (const auto& t : tasks) {
                int64_t lag;
                if (!policy.lag(t, lag))
                    return 2;
                std::cout << t.identity() << ' ' << int(t.state()) << ' ' << lag << ' '
                          << t.account().remaining() << '\n';
            }
        } else if (command == "begin") {
            FairTask* selected;
            if (!policy.begin(now, selected))
                return 2;
        } else if (command == "stop") {
            unsigned blocked;
            if (!(std::cin >> blocked) || blocked > 1 ||
                !policy.stop(now, blocked ? FairStop::blocked : FairStop::ready))
                return 2;
        } else if (command == "wake") {
            unsigned index;
            if (!(std::cin >> index) || index >= 2 || !policy.wake(tasks[index], now))
                return 2;
        } else if (command == "rebase") {
            if (!policy.rebase())
                return 2;
        } else {
            return 2;
        }
    }
    if (policy.current())
        assert(policy.stop(now, FairStop::ready));
    for (auto& t : tasks)
        assert(policy.retire(t, now));
    return std::cin.eof() ? 0 : 2;
}

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--oracle"))
        return oracle();
    lifecycle();
    remote_arrival_and_sole_runner();
    running_class_change();
    migration_and_failure();
    extract_sleepers();
    weighted_service();
    protected_dispatch();
    expedited_wakeup();
    wake_admission();
    protected_arrival_storm();
    protected_weighted_service();
    retirement_reclamation();
    renewal();
    short_wake_admission();
    randomized_transitions();
    puts(
        "Fair policy: lifecycle leases, tickless events, weighted service and 30000 transitions passed");
}
