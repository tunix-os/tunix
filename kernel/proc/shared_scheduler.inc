// Included in thread.cpp's private adapter namespace. Keep Thread locks outside
// domain locks; no domain lock spans a switch, allocation or synchronous RPC.
static_assert(x86::max_cpus <= sched::SharedPolicy::max_cpus);
static_assert(task_resource::thread_limit <= sched::SharedPolicy::max_tasks);
static_assert(TUNIX_SCHED_PROTECT_NS >= 0 && TUNIX_SCHED_PROTECT_NS <= 1000000000);

struct alignas(64) SharedDomain {
    QueuedSpinLock lock;
    sched::SharedPolicy policy;
    unsigned index = 0, active_hint = 0, mobile_hint = 0, mobile = 0, cursor = 0;
    uint64_t cpus_hint = 0, clock = 0, balance_due = UINT64_MAX;
    sched::TaskMask mobile_members = 0;
};

constinit SharedDomain shared_domains[x86::max_cpus]{};
unsigned shared_map[x86::max_cpus]{};
// IRQ exclusion and the one-domain-at-a-time contract pin each node.
constinit QueuedSpinLock::Node shared_nodes[x86::max_cpus];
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
        auto cpus = d_.policy.cpus();
        while (cpus) {
            const auto cpu = unsigned(__builtin_ctzll(cpus));
            cpus &= cpus - 1;
            // Boot-time singleton -> LLC publication changes the mapping only
            // while holding that CPU's old domain lock. Stale empty observers
            // must not overwrite a new domain's idle notification hint.
            if (shared_index(cpu) != d_.index)
                continue;
            const unsigned ready = d_.policy.claimable(cpu);
            auto& hint = schedulers[cpu].shared_work;
            if (__atomic_load_n(&hint, __ATOMIC_RELAXED) != ready)
                __atomic_store_n(&hint, ready, __ATOMIC_RELEASE);
        }
        const auto notify = d_.policy.notifications();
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
        auto pending = notify;
        while (pending) {
            const auto cpu = unsigned(__builtin_ctzll(pending));
            pending &= pending - 1;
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

void shared_initialize() {
    for (unsigned cpu = 0; cpu < x86::max_cpus; ++cpu) {
        shared_domains[cpu].index = cpu;
        shared_check(shared_domains[cpu].policy.configure(1ull << cpu));
        __atomic_store_n(&shared_domains[cpu].cpus_hint, 1ull << cpu, __ATOMIC_RELEASE);
        __atomic_store_n(&shared_map[cpu], cpu, __ATOMIC_RELEASE);
    }
}

void shared_finalize() {
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        const auto mask = x86::topology::get(cpu).llc;
        sched::SharedRates::Workspace* workspace = nullptr;
        if (unsigned(__builtin_ctzll(mask)) == cpu && (mask & (mask - 1))) {
            // Singleton bootstrap domains use the closed-form rate path.
            // Permanent flow scratch is needed only by real multi-CPU LLCs;
            // prepare it outside every domain lock before publishing topology.
            auto* storage = memory::allocate(sizeof(sched::SharedRates::Workspace),
                                             alignof(sched::SharedRates::Workspace));
            shared_check(storage != nullptr);
            workspace = new (storage) sched::SharedRates::Workspace;
        }
        SharedGuard guard(shared_domains[cpu]);
        shared_check(shared_domains[cpu].policy.owned() == 0);
        if (workspace)
            shared_domains[cpu].policy.provide(*workspace);
        if (unsigned(__builtin_ctzll(mask)) == cpu)
            shared_check(shared_domains[cpu].policy.configure(mask));
    }
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        SharedGuard guard(shared_domains[cpu]);
        const auto mask = x86::topology::get(cpu).llc;
        __atomic_store_n(&shared_map[cpu], unsigned(__builtin_ctzll(mask)), __ATOMIC_RELEASE);
    }
    KLOG(info, "scheduler", "shared LLC domains published CPUs=%u", uint64_t(smp::online_count()));
}

uint64_t shared_allowed(Thread& t) {
    return t.migration_pins ? 1ull << t.cpu.value : t.affinity;
}

void shared_mobile(SharedDomain& d, Thread& t, bool ready) {
    const bool mobile = ready && !__atomic_load_n(&t.migration_pins, __ATOMIC_RELAXED) &&
                        (__atomic_load_n(&t.affinity, __ATOMIC_RELAXED) & ~d.policy.cpus());
    if (mobile != t.shared_mobile) {
        if (mobile)
            ++d.mobile;
        else {
            shared_check(d.mobile != 0);
            --d.mobile;
        }
        t.shared_mobile = mobile;
        const auto bit = sched::task_bit(t.shared.index());
        if (mobile)
            d.mobile_members |= bit;
        else
            d.mobile_members &= ~bit;
    }
}

Thread* shared_candidate(SharedDomain& d, sched::TaskMask& remaining) {
    if (!remaining)
        return nullptr;
    const auto higher = remaining & (~sched::TaskMask(0) << d.cursor);
    const auto index = sched::task_first(higher ? higher : remaining);
    remaining &= ~sched::task_bit(index);
    d.cursor = (index + 1) % sched::SharedPolicy::max_tasks;
    return shared_thread(d.policy.member(index));
}

void shared_enqueue(Thread& t, x86::CpuId destination = automatic_cpu) {
    shared_check(!t.on_cpu);
    const auto allowed = shared_allowed(t);
    auto target = destination.value < x86::max_cpus && (allowed & (1ull << destination.value))
                      ? destination
                      : placement(t);
    if (t.shared.owner()) {
        auto& old = shared_domains[t.shared_domain];
        if (allowed & old.policy.cpus()) {
            SharedGuard guard(old);
            // Keep queue accounting attached to a permitted CPU in this domain.
            if (!(allowed & old.policy.cpus() & (1ull << t.cpu.value)))
                t.cpu = {unsigned(__builtin_ctzll(allowed & old.policy.cpus()))};
            __atomic_store_n(&t.state, State::ready, __ATOMIC_RELEASE);
            shared_check(
                old.policy.publish(t.shared, shared_time(old), allowed & old.policy.cpus()));
            shared_mobile(old, t, true);
            __atomic_add_fetch(&schedulers[t.cpu.value].load, 1u, __ATOMIC_RELAXED);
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
        shared_check(d.policy.admit(t.shared, shared_time(d), allowed & d.policy.cpus()));
        shared_mobile(d, t, true);
        __atomic_add_fetch(&schedulers[t.cpu.value].load, 1u, __ATOMIC_RELAXED);
    }
}

void shared_stop(Thread& t, sched::SharedStop disposition) {
    auto& d = shared_domains[t.shared_domain];
    {
        SharedGuard guard(d);
        shared_check(d.policy.stop(x86::current_cpu().id.value, shared_time(d), disposition));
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
    const auto destination_mask = __atomic_load_n(&destination.cpus_hint, __ATOMIC_ACQUIRE);
    auto outside = online_mask() & ~destination_mask;
    if (!outside)
        return;
    const auto peer = sched::next_peer(outside, scheduler().shared_peers.remote);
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
        const auto destination_cpus = unsigned(__builtin_popcountll(destination_mask));
        const auto source_cpus = unsigned(__builtin_popcountll(d.policy.cpus()));
        const auto destination_load = __atomic_load_n(&destination.active_hint, __ATOMIC_RELAXED);
        if (d.policy.active() * destination_cpus <
            destination_load * source_cpus + source_cpus + destination_cpus)
            return;
        auto remaining = d.mobile_members;
        for (unsigned scan = 0; scan < 4 && remaining; ++scan) {
            auto* t = shared_candidate(d, remaining);
#if TUNIX_PERF_TESTS
            ++scheduler().statistics.assist_threads;
#endif
            if (!t || !t->shared_mobile || now < t->shared_after ||
                !(__atomic_load_n(&t->affinity, __ATOMIC_RELAXED) & (1ull << cpu)))
                continue;
            shared_mobile(d, *t, false);
            shared_check(d.policy.extract(t->shared, now));
            __atomic_sub_fetch(&schedulers[t->cpu.value].load, 1u, __ATOMIC_RELAXED);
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
    auto& d = shared_domains[shared_index(cpu)];
    Thread* t;
    {
        SharedGuard guard(d);
        sched::SharedTask* selected;
        shared_check(d.policy.begin(cpu, shared_time(d), tuning::get(tuning::scheduler_protection), selected));
        t = shared_thread(selected);
        if (t) {
            shared_mobile(d, *t, false);
            __atomic_sub_fetch(&schedulers[t->cpu.value].load, 1u, __ATOMIC_RELAXED);
        }
    }
    if (!t)
        shared_pull();
    return t;
}

bool shared_demand(SharedDomain& d) {
    return d.mobile && d.policy.active() > unsigned(__builtin_popcountll(d.policy.cpus()));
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
        auto remaining = d.mobile_members;
        for (unsigned scan = 0; scan < 4 && remaining; ++scan) {
            auto* t = shared_candidate(d, remaining);
#if TUNIX_PERF_TESTS
            ++scheduler().statistics.assist_threads;
#endif
            if (!t || !t->shared_mobile || now < t->shared_after)
                continue;
            auto outside =
                __atomic_load_n(&t->affinity, __ATOMIC_RELAXED) & online_mask() & ~d.policy.cpus();
            if (!outside)
                continue;
            const auto peer = sched::next_peer(outside, t->shared_peers.remote);
            auto& other = shared_domains[shared_index(peer)];
            const auto load = __atomic_load_n(&other.active_hint, __ATOMIC_RELAXED);
            const auto local_cpus = unsigned(__builtin_popcountll(d.policy.cpus()));
            const auto other_cpus =
                unsigned(__builtin_popcountll(__atomic_load_n(&other.cpus_hint, __ATOMIC_ACQUIRE)));
#if TUNIX_PERF_TESTS
            ++scheduler().statistics.assist_peers;
#endif
            if (d.policy.active() * other_cpus >= load * local_cpus + local_cpus + other_cpus) {
                shared_mobile(d, *t, false);
                shared_check(d.policy.extract(t->shared, now));
                __atomic_sub_fetch(&schedulers[t->cpu.value].load, 1u, __ATOMIC_RELAXED);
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
        const auto source = x86::topology::get(x86::current_cpu().id.value);
        const auto destination = x86::topology::get(selected->cpu.value);
        scheduler().statistics.assist_cross_llc += source.cache_known && destination.cache_known &&
                                                   !(source.llc & (1ull << selected->cpu.value));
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
        shared_check(d.policy.observe(cpu, now, decision, 50000));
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
            !(__atomic_load_n(&s.current->affinity, __ATOMIC_RELAXED) & (1ull << cpu)))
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
        SharedGuard guard(shared_domains[t.shared_domain]);
        if (t.shared.owner() && t.shared.state() == sched::SharedState::running)
            cpu = {t.shared.cpu()};
    }
    __atomic_store_n(&schedulers[cpu.value].force_reschedule, true, __ATOMIC_RELEASE);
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
        const auto allowed = shared_allowed(t) & d.policy.cpus();
        if (allowed) {
            shared_check(d.policy.affinity(t.shared, shared_time(d), allowed));
            shared_mobile(d, t, t.shared.state() == sched::SharedState::ready);
        } else if (t.shared.state() == sched::SharedState::ready) {
            shared_mobile(d, t, false);
            shared_check(d.policy.extract(t.shared, shared_time(d)));
            __atomic_sub_fetch(&schedulers[t.cpu.value].load, 1u, __ATOMIC_RELAXED);
            move = true;
        }
        if (t.shared.state() == sched::SharedState::running) {
            const x86::CpuId cpu{t.shared.cpu()};
            __atomic_store_n(&schedulers[cpu.value].force_reschedule, true, __ATOMIC_RELEASE);
            kick(cpu);
        }
    }
    if (move)
        shared_enqueue(t);
}
