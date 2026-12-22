// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Included in thread.cpp's private adapter namespace. Keep Thread locks outside
// domain locks; no domain lock spans a switch, allocation or synchronous RPC.
static_assert(TUNIX_SCHED_PROTECT_NS >= 0 && TUNIX_SCHED_PROTECT_NS <= 1000000000);

struct alignas(64) SharedDomain {
    QueuedSpinLock lock;
    sched::SharedPolicy policy;
    unsigned index = 0, active_hint = 0, mobile_hint = 0, mobile = 0, cpus_hint = 1;
    uint64_t clock = 0, balance_due = UINT64_MAX;
    OwnedArray<unsigned> cpus;
    OwnedArray<uint64_t> affinity_scratch;
    uint64_t inline_affinity{};
    Thread* next_candidate = nullptr;

    unsigned global(unsigned slot) const {
        return cpus.size ? cpus[slot] : index;
    }
};

BootCpuArray<SharedDomain> shared_domains;
BootCpuArray<unsigned> shared_map, shared_local;
BootCpuArray<x86::CpuBitmap> shared_notifications;
unsigned largest_shared_domain = 1;
// IRQ exclusion and the one-domain-at-a-time contract pin each node.
BootCpuArray<QueuedSpinLock::Node> shared_nodes;
constexpr uint64_t shared_balance_interval = 5000000;

void shared_check(bool ok) {
    if (!ok)
        debug::panic("scheduler", "shared EEVDF accounting/ownership failure");
}

Thread* shared_thread(sched::SharedTask* task) {
    return task ? static_cast<Thread::SharedTask*>(task)->thread : nullptr;
}

unsigned shared_index(unsigned cpu) {
    return __atomic_load_n(&shared_map[cpu], __ATOMIC_ACQUIRE);
}

uint64_t shared_time(SharedDomain& d) {
    const auto now = clock::now();
    if (now > d.clock)
        d.clock = now;
    return d.clock;
}

class SharedGuard {
public:
    explicit SharedGuard(SharedDomain& d) : d_(d), flags_(x86::irq_save()) {
#if TUNIX_PERF_TESTS
        const auto before = clock::now();
        bool contended = false;
        d_.lock.lock(shared_nodes[x86::current_cpu().id.value], &contended);
        acquired_ = clock::now();
        rebuilds_ = d_.policy.rebuilds();
        flows_ = d_.policy.flows();
        auto& stats = scheduler().statistics.queue;
        ++stats.acquisitions;
        stats.contentions += contended;
        stats.acquire_ns += acquired_ - before;
#else
        d_.lock.lock(shared_nodes[x86::current_cpu().id.value]);
#endif
    }

    ~SharedGuard() {
        if (__atomic_load_n(&d_.cpus_hint, __ATOMIC_RELAXED) != d_.policy.cpus())
            __atomic_store_n(&d_.cpus_hint, d_.policy.cpus(), __ATOMIC_RELEASE);
        __atomic_store_n(&d_.active_hint, d_.policy.active(), __ATOMIC_RELAXED);
        __atomic_store_n(&d_.mobile_hint, d_.mobile, __ATOMIC_RELAXED);
        auto& notify = shared_notifications[x86::current_cpu().id.value];
        for (unsigned slot = 0; slot < d_.policy.cpus(); ++slot) {
            const auto cpu = d_.global(slot);
            const bool kick_slot = d_.policy.take_notification(slot);
            // Boot-time singleton -> LLC publication changes the mapping only
            // while holding that CPU's old domain lock. Stale empty observers
            // must not overwrite a new domain's idle notification hint.
            if (shared_index(cpu) != d_.index)
                continue;
            if (kick_slot)
                notify.set(cpu);
            const unsigned ready = d_.policy.claimable(slot);
            auto& hint = scheduler_for(cpu).shared_work;
            if (__atomic_load_n(&hint, __ATOMIC_RELAXED) != ready)
                __atomic_store_n(&hint, ready, __ATOMIC_RELEASE);
        }
#if TUNIX_PERF_TESTS
        auto& stats = scheduler().statistics;
        const auto held = clock::now() - acquired_;
        stats.queue.hold_ns += held;
        if (held > stats.shared_hold_max_ns)
            stats.shared_hold_max_ns = held;
        stats.shared_rebuilds += d_.policy.rebuilds() - rebuilds_;
        stats.shared_flows += d_.policy.flows() - flows_;
#endif
        d_.lock.unlock(shared_nodes[x86::current_cpu().id.value]);
        for (size_t word = 0; word < notify.words(); ++word)
            for (auto pending = notify.drain(word); pending; pending &= pending - 1) {
                const auto cpu = unsigned(word * 64 + __builtin_ctzll(pending));
                if (shared_index(cpu) == d_.index)
                    kick({cpu});
            }
        x86::irq_restore(flags_);
    }

    SharedGuard(const SharedGuard&) = delete;
    SharedGuard& operator=(const SharedGuard&) = delete;

private:
    SharedDomain& d_;
    x86::IrqState flags_;
#if TUNIX_PERF_TESTS
    uint64_t acquired_ = 0, rebuilds_ = 0, flows_ = 0;
#endif
};

void shared_initialize(unsigned cpu) {
    auto& domain = shared_domains[cpu];
    domain.index = cpu;
    sched::SharedPolicy::Layout initial;
    shared_check(initial.prepare(1) && domain.policy.configure(
        static_cast<sched::SharedPolicy::Layout&&>(initial)));
    __atomic_store_n(&shared_map[cpu], cpu, __ATOMIC_RELEASE);
}

bool prepare_shared_domains(size_t aps) {
    if (!shared_domains.prepare(aps) || !shared_map.prepare(aps) || !shared_nodes.prepare(aps) ||
        !shared_local.prepare(aps) || !shared_notifications.prepare(aps))
        return false;
    for (unsigned cpu = 0; cpu <= aps; ++cpu)
        if (!shared_notifications[cpu].configure(aps + 1))
            return false;
    for (unsigned cpu = 1; cpu <= aps; ++cpu)
        shared_initialize(cpu);
    return true;
}

unsigned shared_online_words() {
    return 1 + (smp::online_count() - 1) / 64;
}

uint64_t shared_online_word(unsigned word) {
    const auto count = smp::online_count();
    return word * 64 < count ? x86::cpu_bits(count - word * 64) : 0;
}

unsigned shared_leader(unsigned cpu) {
    for (unsigned w = 0; w < shared_online_words(); ++w)
        if (const auto mask = x86::topology::get(cpu, w).llc)
            return w * 64 + __builtin_ctzll(mask);
    return cpu;
}

void shared_finalize() {
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        if (shared_leader(cpu) != cpu)
            continue;
        unsigned processors = 0;
        for (unsigned w = 0; w < shared_online_words(); ++w)
            processors += __builtin_popcountll(x86::topology::get(cpu, w).llc);
        if (processors == 1)
            continue;
        // Prepare exact domain storage before taking any domain lock.
        using Workspace = sched::SharedRates::Workspace;
        using Layout = sched::SharedPolicy::Layout;
        auto* storage = memory::allocate(sizeof(Workspace), alignof(Workspace));
        shared_check(storage != nullptr);
        auto* workspace = new (storage) Workspace;
        Layout layout;
        OwnedArray<unsigned> members;
        OwnedArray<uint64_t> scratch;
        shared_check(layout.prepare(processors) && members.allocate(processors) &&
                     workspace->prepare(processors, task_resource::limits().threads) &&
                     scratch.allocate(1 + (processors - 1) / 64));

        unsigned slot = 0;
        for (unsigned w = 0; w < shared_online_words(); ++w)
            for (auto mask = x86::topology::get(cpu, w).llc; mask; mask &= mask - 1)
                members[slot++] = w * 64 + __builtin_ctzll(mask);
        if (processors > largest_shared_domain)
            largest_shared_domain = processors;
        auto& domain = shared_domains[cpu];
        SharedGuard guard(domain);
        shared_check(domain.policy.owned() == 0);
        domain.cpus = static_cast<OwnedArray<unsigned>&&>(members);
        domain.affinity_scratch = static_cast<OwnedArray<uint64_t>&&>(scratch);
        domain.policy.provide(*workspace);
        shared_check(domain.policy.configure(static_cast<Layout&&>(layout)));
    }
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        // Publish local index with the same release that publishes the leader.
        SharedGuard guard(shared_domains[cpu]);
        const auto leader = shared_leader(cpu);
        const auto& domain = shared_domains[leader];
        unsigned slot = 0;
        while (slot < domain.policy.cpus() && domain.global(slot) != cpu)
            ++slot;
        shared_check(slot < domain.policy.cpus());
        shared_local[cpu] = slot;
        __atomic_store_n(&shared_map[cpu], leader, __ATOMIC_RELEASE);
    }
    KLOG(info, "scheduler", "shared LLC domains published CPUs=%u largest=%u",
         uint64_t(smp::online_count()), uint64_t(largest_shared_domain));
}

bool shared_admits(const Thread& t, unsigned cpu) {
    return t.migration_pins ? t.cpu.value == cpu : t.affinity.contains(cpu);
}

unsigned shared_first_allowed(const SharedDomain& d, const Thread& t) {
    for (unsigned slot = 0; slot < d.policy.cpus(); ++slot)
        if (shared_admits(t, d.global(slot)))
            return d.global(slot);
    return UINT32_MAX;
}

sched::SharedPolicy::Mask shared_allowed(SharedDomain& d, const Thread& t) {
    auto* words = d.affinity_scratch.size ? d.affinity_scratch.data : &d.inline_affinity;
    const unsigned count = 1 + (d.policy.cpus() - 1) / 64;
    for (unsigned w = 0; w < count; ++w)
        words[w] = 0;
    for (unsigned slot = 0; slot < d.policy.cpus(); ++slot)
        if (shared_admits(t, d.global(slot)))
            words[slot / 64] |= uint64_t(1) << (slot % 64);
    return {words, count};
}

bool shared_outside_allowed(const SharedDomain& d, const Thread& t) {
    for (unsigned word = 0; word < t.affinity.words(); ++word)
        if (t.affinity[word] & shared_online_word(word) & ~x86::topology::get(d.index, word).llc)
            return true;
    return false;
}

unsigned shared_peer(const SharedDomain& d, unsigned& cursor, const Thread* task = nullptr) {
    unsigned peer = UINT32_MAX;
    sched::visit_peers(shared_online_words(), cursor, [&](unsigned word) {
        const auto outside = shared_online_word(word) & ~x86::topology::get(d.index, word).llc;
        return task ? outside & task->affinity[word] : outside;
    }, [&](unsigned selected) {
        peer = selected;
        return false;
    });
    return peer;
}

void shared_mobile(SharedDomain& d, Thread& t, bool ready) {
    const bool mobile = ready && !__atomic_load_n(&t.migration_pins, __ATOMIC_RELAXED) &&
                        shared_outside_allowed(d, t);
    if (mobile == (t.mobile_next != nullptr))
        return;
    if (mobile) {
        // Insert behind the rotating cursor; a fresh arrival cannot displace
        // a ready candidate that has already waited for its turn.
        if (auto* head = d.next_candidate) {
            t.mobile_next = head;
            t.mobile_prev = head->mobile_prev;
            t.mobile_prev->mobile_next = &t;
            head->mobile_prev = &t;
        } else {
            d.next_candidate = t.mobile_next = t.mobile_prev = &t;
        }
        ++d.mobile;
    } else {
        shared_check(d.mobile != 0);
        if (d.next_candidate == &t)
            d.next_candidate = t.mobile_next == &t ? nullptr : t.mobile_next;
        t.mobile_next->mobile_prev = t.mobile_prev;
        t.mobile_prev->mobile_next = t.mobile_next;
        t.mobile_next = t.mobile_prev = nullptr;
        --d.mobile;
    }
}

Thread* shared_candidate(SharedDomain& d) {
    auto* next = d.next_candidate;
    d.next_candidate = next->mobile_next;
    return next;
}

void shared_enqueue(Thread& t, x86::CpuId destination = automatic_cpu) {
    shared_check(!t.on_cpu);
    auto target = destination.value < smp::online_count() && shared_admits(t, destination.value)
                      ? destination : placement(t);
    if (t.shared.owner()) {
        auto& old = shared_domains[t.shared_domain];
        if (const auto first = shared_first_allowed(old, t); first != UINT32_MAX) {
            SharedGuard guard(old);
            // Keep queue accounting attached to a permitted CPU in this domain.
            if (shared_index(t.cpu.value) != old.index || !shared_admits(t, t.cpu.value))
                t.cpu = {first};
            __atomic_store_n(&t.state, State::ready, __ATOMIC_RELEASE);
            shared_check(
                old.policy.publish(t.shared, shared_time(old), shared_allowed(old, t)));
            shared_mobile(old, t, true);
            __atomic_add_fetch(&scheduler_for(t.cpu.value).load, 1u, __ATOMIC_RELAXED);
            return;
        }
        {
            SharedGuard guard(old);
            shared_mobile(old, t, false);
            shared_check(old.policy.extract(t.shared, shared_time(old)));
        }
    }
    t.cpu = target;
    t.shared_domain = shared_index(target.value);
    auto& d = shared_domains[t.shared_domain];
    {
        SharedGuard guard(d);
        if (!t.shared_lease) {
            retain(t);
            t.shared_lease = true;
        }
        __atomic_store_n(&t.state, State::ready, __ATOMIC_RELEASE);
        shared_check(d.policy.admit(t.shared, shared_time(d), shared_allowed(d, t)));
        shared_mobile(d, t, true);
        __atomic_add_fetch(&scheduler_for(t.cpu.value).load, 1u, __ATOMIC_RELAXED);
    }
}

void shared_stop(Thread& t, sched::SharedStop disposition) {
    auto& d = shared_domains[t.shared_domain];
    {
        SharedGuard guard(d);
        shared_check(d.policy.stop(shared_local[x86::current_cpu().id.value], shared_time(d), disposition));
    }
    if (disposition == sched::SharedStop::retired) {
        shared_check(t.shared_lease);
        t.shared_lease = false;
        release(t);
    }
}

void shared_pull() {
    const auto cpu = x86::current_cpu().id.value;
    auto& destination = shared_domains[shared_index(cpu)];
    const auto peer = shared_peer(destination, scheduler().shared_peers.remote);
    if (peer == UINT32_MAX)
        return;
    auto& d = shared_domains[shared_index(peer)];
    if (!__atomic_load_n(&d.mobile_hint, __ATOMIC_RELAXED))
        return;
    Thread* selected = nullptr;
    {
        SharedGuard guard(d);
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.steal_probes;
        ++scheduler().statistics.assist_peers;
#endif
        const auto now = shared_time(d);
        const auto destination_cpus = __atomic_load_n(&destination.cpus_hint, __ATOMIC_ACQUIRE);
        const auto source_cpus = d.policy.cpus();
        const auto destination_load = __atomic_load_n(&destination.active_hint, __ATOMIC_RELAXED);
        if (uint64_t(d.policy.active()) * destination_cpus <
            uint64_t(destination_load) * source_cpus + source_cpus + destination_cpus)
            return;
        const unsigned candidates = d.mobile;
        for (unsigned scan = 0; scan < 4 && scan < candidates; ++scan) {
            auto* t = shared_candidate(d);
#if TUNIX_PERF_TESTS
            ++scheduler().statistics.assist_threads;
#endif
            if (now < t->shared_after ||
                !t->affinity.contains(cpu))
                continue;
            shared_mobile(d, *t, false);
            shared_check(d.policy.extract(t->shared, now));
            __atomic_sub_fetch(&scheduler_for(t->cpu.value).load, 1u, __ATOMIC_RELAXED);
            t->shared_after = now + shared_balance_interval;
            selected = t;
            break;
        }
    }
    if (selected) {
        LockedIrq state(selected->lock);
        shared_check(!selected->on_cpu && selected->state == State::ready);
        shared_enqueue(*selected, {cpu});
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.steals;
#endif
    }
}

Thread* shared_take() {
    const auto cpu = x86::current_cpu().id.value;
    // A dispatcher can park using the published hint. An enqueue replaces
    // the hint before kicking, so empty owners need not serialize unrelated
    // idle wakes on this LLC's queue lock.
    if (!__atomic_load_n(&scheduler().shared_work, __ATOMIC_ACQUIRE)) {
        shared_pull();
        return nullptr;
    }
    auto& d = shared_domains[shared_index(cpu)];
    Thread* t;
    {
        SharedGuard guard(d);
        if (shared_index(cpu) != d.index)
            return nullptr; // Boot publication replaced this singleton.
        sched::SharedTask* selected;
        shared_check(d.policy.begin(shared_local[cpu], shared_time(d),
                                    tuning::get(tuning::scheduler_protection), selected));
        t = shared_thread(selected);
        if (t) {
            shared_mobile(d, *t, false);
            __atomic_sub_fetch(&scheduler_for(t->cpu.value).load, 1u, __ATOMIC_RELAXED);
        }
    }
    if (!t)
        shared_pull();
    return t;
}

bool shared_demand(SharedDomain& d) {
    return d.mobile && d.policy.active() > d.policy.cpus();
}

void shared_assist() {
    auto& d = shared_domains[shared_index(x86::current_cpu().id.value)];
    if (!__atomic_load_n(&d.mobile_hint, __ATOMIC_RELAXED))
        return;
    Thread* selected = nullptr;
    x86::CpuId target = automatic_cpu;
    uint64_t now;
    {
        SharedGuard guard(d);
        now = shared_time(d);
        if (!shared_demand(d)) {
            d.balance_due = UINT64_MAX;
            return;
        }
        if (d.balance_due != UINT64_MAX && now < d.balance_due)
            return;
        d.balance_due = now + shared_balance_interval;
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.assist_attempts;
#endif
        const unsigned candidates = d.mobile;
        for (unsigned scan = 0; scan < 4 && scan < candidates; ++scan) {
            auto* t = shared_candidate(d);
#if TUNIX_PERF_TESTS
            ++scheduler().statistics.assist_threads;
#endif
            if (now < t->shared_after)
                continue;
            const auto peer = shared_peer(d, t->shared_peers.remote, t);
            if (peer == UINT32_MAX)
                continue;
            auto& other = shared_domains[shared_index(peer)];
            const auto load = __atomic_load_n(&other.active_hint, __ATOMIC_RELAXED);
            const auto local_cpus = d.policy.cpus();
            const auto other_cpus = __atomic_load_n(&other.cpus_hint, __ATOMIC_ACQUIRE);
#if TUNIX_PERF_TESTS
            ++scheduler().statistics.assist_peers;
#endif
            if (uint64_t(d.policy.active()) * other_cpus >=
                uint64_t(load) * local_cpus + local_cpus + other_cpus) {
                shared_mobile(d, *t, false);
                shared_check(d.policy.extract(t->shared, now));
                __atomic_sub_fetch(&scheduler_for(t->cpu.value).load, 1u, __ATOMIC_RELAXED);
                selected = t;
                target = {peer};
            }
            break;
        }
    }
    if (selected) {
        LockedIrq state(selected->lock);
        shared_check(!selected->on_cpu && selected->state == State::ready);
        selected->shared_after = now + shared_balance_interval;
        shared_enqueue(*selected, target);
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.assist_pushes;
        const auto source = x86::topology::get(x86::current_cpu().id.value, selected->cpu.value / 64);
        const auto destination = x86::topology::get(selected->cpu.value);
        scheduler().statistics.assist_cross_llc += source.cache_known && destination.cache_known &&
                                                   !(source.llc & (1ull << (selected->cpu.value % 64)));
#endif
    }
}

bool shared_preempt() {
    auto& s = scheduler();
    const auto cpu = x86::current_cpu().id.value;
    auto& d = shared_domains[shared_index(cpu)];
    bool preempt;
    {
        SharedGuard guard(d);
        const auto now = shared_time(d);
        sched::SharedDecision decision;
        shared_check(d.policy.observe(shared_local[cpu], now, decision, 50000));
        s.deadline = decision.after_ns < UINT64_MAX - now ? now + decision.after_ns : UINT64_MAX;
        const bool demand = shared_demand(d);
        if (!demand)
            d.balance_due = UINT64_MAX;
        else if (d.balance_due == UINT64_MAX)
            d.balance_due = now + shared_balance_interval;
        const bool balance = demand && now >= d.balance_due;
        s.deadline = sched::balance_event(d.balance_due, s.deadline);
        const bool forced = __atomic_exchange_n(&s.force_reschedule, false, __ATOMIC_ACQ_REL);
        preempt = decision.preempt || balance || forced ||
                  (!worker_started() && x86::current_cpu().deferred.pending());
        if (s.current && !s.current->migration_pins &&
            !s.current->affinity.contains(cpu))
            preempt = true;
#if TUNIX_PERF_TESTS
        ++s.statistics.policy_checks;
        s.statistics.policy_preempts += decision.preempt;
        s.statistics.balance_expiries += balance;
#endif
    }
    timer::refresh();
    return preempt;
}

void shared_notify(Thread& t) {
    auto cpu = t.cpu;
    if (t.shared_lease) {
        auto& domain = shared_domains[t.shared_domain];
        SharedGuard guard(domain);
        if (t.shared.owner() && t.shared.state() == sched::SharedState::running)
            cpu = {domain.global(t.shared.cpu())};
    }
    __atomic_store_n(&scheduler_for(cpu.value).force_reschedule, true, __ATOMIC_RELEASE);
    kick(cpu);
}

void shared_affinity(Thread& t) {
    if (!t.shared_lease)
        return;
    auto& d = shared_domains[t.shared_domain];
    bool move = false;
    {
        SharedGuard guard(d);
        // A balancer may have detached the queued task before this Thread
        // lock was acquired. Its owning lease will revalidate the new mask.
        if (!t.shared.owner())
            return;
        if (shared_first_allowed(d, t) != UINT32_MAX) {
            shared_check(d.policy.affinity(t.shared, shared_time(d), shared_allowed(d, t)));
            shared_mobile(d, t, t.shared.state() == sched::SharedState::ready);
        } else if (t.shared.state() == sched::SharedState::ready) {
            shared_mobile(d, t, false);
            shared_check(d.policy.extract(t.shared, shared_time(d)));
            __atomic_sub_fetch(&scheduler_for(t.cpu.value).load, 1u, __ATOMIC_RELAXED);
            move = true;
        }
        if (t.shared.state() == sched::SharedState::running) {
            const x86::CpuId cpu{d.global(t.shared.cpu())};
            __atomic_store_n(&scheduler_for(cpu.value).force_reschedule, true, __ATOMIC_RELEASE);
            kick(cpu);
        }
    }
    if (move)
        shared_enqueue(t);
}
