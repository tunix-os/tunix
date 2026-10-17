#include <kernel/performance.hpp>
#include <kernel/scheduler_stats.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>
#include <kernel/smp.hpp>
#include <kernel/clock.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/cpu_policy.hpp>
#include <new>

namespace kernel {
namespace {
constexpr auto color = console::Color::light_gray;
constexpr unsigned repetitions = 4; // First repetition warms each workload.
constexpr uint64_t duration = 200000000;

void require(bool condition, unsigned line = __builtin_LINE()) {
    if (!condition) {
        KLOG(error, "sched-bench", "workload invariant failed line=%u", uint64_t(line));
        debug::panic("sched-bench", "workload invariant failed");
    }
}

void finish(thread::Thread& task, thread::RunStatistics& stats) {
    require(thread::join(task, clock::now() + 5000000000) == thread::WaitResult::ready);
    require(thread::run_statistics(task, stats));
    require(stats.runnable_samples == stats.dispatches);
    uint64_t samples = 0;
    for (auto count : stats.runnable_histogram)
        samples += count;
    require(samples == stats.dispatches && stats.clock_regressions == 0);
}

void print(const char* name, unsigned sample, unsigned task, uint64_t operations,
           const thread::RunStatistics& s) {
    console::printf(
        color,
        "sched-task name=%s sample=%u task=%u ops=%u scheduled_ns=%u dispatches=%u "
        "preemptions=%u migrations=%u cross_llc=%u parks=%u ready_ns=%u ready_max_ns=%u "
        "bursts=%u burst_ns=%u burst_max_ns=%u\n",
        name, uint64_t(sample), uint64_t(task), operations, s.scheduled_ns, s.dispatches,
        s.preemptions, s.migrations, s.cross_llc_migrations, s.parks, s.runnable_ns,
        s.runnable_max_ns, s.bursts, s.burst_total_ns, s.burst_max_ns);
    for (unsigned bucket = 0; bucket < 32; ++bucket)
        if (s.runnable_histogram[bucket])
            console::printf(color, "sched-hist name=%s sample=%u task=%u bucket=%u count=%u\n",
                            name, uint64_t(sample), uint64_t(task), uint64_t(bucket),
                            s.runnable_histogram[bucket]);
}

struct alignas(64) Work {
    thread::Completion* gate;
    uint64_t* end;
    uint64_t operations = 0, checksum = 1;
    thread::CpuMask allowed = 0, visited = 0;
    bool sleeper = false;
    bool churn = false;
    bool streaming = false;
    const uint64_t* buffer = nullptr;
    size_t words = 0;
};

void compute(void* pointer) {
    auto& w = *static_cast<Work*>(pointer);
    require(w.gate->wait() == thread::WaitResult::ready);
    while (clock::now() < *w.end) {
        {
            x86::IrqGuard guard;
            const auto bit = 1ull << x86::current_cpu().id.value;
            require(w.allowed & bit);
            w.visited |= bit;
        }
        // Dependent scalar work with a visible checksum. No cooperative yield:
        // competing compute threads must progress through IRQ preemption.
        if (w.streaming) {
            // Sequential read bandwidth, with an observable running checksum.
            // Private buffers exceed the LLC in aggregate; wrap is power-of-two.
            for (unsigned i = 0; i < 256; ++i)
                w.checksum += w.buffer[(w.operations + i) & (w.words - 1)];
            asm volatile("" : "+r"(w.checksum));
        } else {
            for (unsigned i = 0; i < 256; ++i) {
                w.checksum ^= w.checksum << 13;
                w.checksum ^= w.checksum >> 7;
                w.checksum ^= w.checksum << 17;
                if (w.buffer)
                    w.checksum += w.buffer[(w.checksum >> 8) & (w.words - 1)];
                asm volatile("" : "+r"(w.checksum));
            }
        }
        w.operations += 256;
        if (w.sleeper)
            require(thread::sleep_until(clock::now() + 1000000));
        if (w.churn && !(w.operations & 8191)) {
            const auto target = (x86::current_cpu().id.value + 1) % smp::online_count();
            require(thread::set_affinity(*thread::current(), 1ull << target));
            thread::yield();
            require(x86::current_cpu().id.value == target);
        }
    }
}

void counters(thread::SchedulerStatistics* samples) {
    for (unsigned i = 0; i < smp::online_count(); ++i)
        require(thread::scheduler_statistics(i, samples[i]));
}

void print_counters(const char* name, unsigned sample, const thread::SchedulerStatistics* before,
                    const thread::SchedulerStatistics* after_samples) {
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        const auto& after = after_samples[cpu];
        const auto& b = before[cpu];
        console::printf(
            color,
            "sched-cpu name=%s sample=%u cpu=%u locks=%u contended=%u acquire_ns=%u "
            "hold_ns=%u kicks=%u sent=%u coalesced=%u received=%u probes=%u steals=%u slices=%u "
            "policy_checks=%u policy_preempts=%u dispatch_preempts=%u short_events=%u "
            "timer_programs=%u timer_reuses=%u assist_attempts=%u assist_peers=%u "
            "assist_threads=%u assist_pushes=%u assist_cross_llc=%u balance_expiries=%u "
            "shared_rebuilds=%u shared_flows=%u shared_lifetime_hold_max_ns=%u\n",
            name, uint64_t(sample), uint64_t(cpu), after.queue.acquisitions - b.queue.acquisitions,
            after.queue.contentions - b.queue.contentions,
            after.queue.acquire_ns - b.queue.acquire_ns, after.queue.hold_ns - b.queue.hold_ns,
            after.local_kicks - b.local_kicks, after.remote_ipis - b.remote_ipis,
            after.coalesced_ipis - b.coalesced_ipis, after.received_ipis - b.received_ipis,
            after.steal_probes - b.steal_probes, after.steals - b.steals,
            after.slice_expiries - b.slice_expiries, after.policy_checks - b.policy_checks,
            after.policy_preempts - b.policy_preempts,
            after.dispatch_preempts - b.dispatch_preempts, after.short_events - b.short_events,
            after.timer_programs - b.timer_programs, after.timer_reuses - b.timer_reuses,
            after.assist_attempts - b.assist_attempts, after.assist_peers - b.assist_peers,
            after.assist_threads - b.assist_threads, after.assist_pushes - b.assist_pushes,
            after.assist_cross_llc - b.assist_cross_llc,
            after.balance_expiries - b.balance_expiries, after.shared_rebuilds - b.shared_rebuilds,
            after.shared_flows - b.shared_flows, after.shared_hold_max_ns);
    }
}

void load(const char* name, unsigned kind, unsigned sample) {
    const auto cpus = smp::online_count();
    const unsigned count = kind == 0 || kind == 3 || kind == 5 ? 4 : cpus * 2;
    thread::Thread* tasks[x86::max_cpus * 2]{};
    Work work[x86::max_cpus * 2]{};
    thread::RunStatistics results[x86::max_cpus * 2]{};
    thread::SchedulerStatistics before[x86::max_cpus];
    thread::SchedulerStatistics after[x86::max_cpus];
    thread::Completion gate;
    uint64_t end = 0;
    process::Process* owners[2]{};
    memory::PageAllocation buffers[x86::max_cpus * 2]{};
    const bool grouped = kind == 7 || kind == 8;
    if (grouped) {
        for (auto& owner : owners) {
            owner = process::create_kernel("cache-benchmark");
            require(owner != nullptr);
        }
        const unsigned allocations = kind == 7 ? 2 : count;
        const unsigned megabytes = kind == 7 ? 32 : cpus > 8 ? 4 : 16;
        for (unsigned i = 0; i < allocations; ++i) {
            buffers[i] = memory::allocate_pages(megabytes * 256);
            require(buffers[i].base);
            auto* words = static_cast<uint64_t*>(buffers[i].base);
            for (size_t n = 0; n < buffers[i].count * 512; ++n)
                words[n] = n * 17 + i + 1;
        }
        // Real execution seeds each group's history and data cache before the
        // measured children are placed. No synthetic scheduler observations.
        Work warm[4];
        thread::Thread* seeds[4];
        thread::Completion ready;
        uint64_t warm_end = clock::now() + 150000000;
        unsigned remote = 0;
        for (unsigned cpu = 1; cpu < cpus; ++cpu)
            if (!(x86::topology::get(0).llc & (1ull << cpu))) {
                remote = cpu;
                break;
            }
        for (unsigned i = 0; i < 4; ++i) {
            const auto group = i / 2, cpu = group ? remote : 0;
            warm[i] = {&ready, &warm_end, 0, i + 1ull, 1ull << cpu};
            warm[i].buffer = static_cast<const uint64_t*>(buffers[group].base);
            warm[i].words = buffers[group].count * 512;
            warm[i].streaming = kind == 8;
            seeds[i] = thread::create(*owners[group], compute, &warm[i], {cpu});
            require(seeds[i]);
        }
        warm_end = clock::now() + 150000000;
        ready.signal();
        for (auto* seed : seeds) {
            thread::RunStatistics discarded;
            finish(*seed, discarded);
            require(thread::reap(*seed));
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t mask = kind == 2 || kind >= 6 || (kind == 4 && i >= cpus)
                                  ? x86::cpu_bits(cpus)
                              : kind == 1 || kind == 4 ? 1ull << (i % cpus)
                                                       : 1;
        work[i] = {&gate, &end, 0, i + 1ull, mask, 0, kind == 3 && i == 0};
        work[i].churn = kind == 9;
        work[i].streaming = kind == 8;
        if (grouped) {
            const auto buffer = kind == 7 ? i % 2 : i;
            work[i].buffer = static_cast<const uint64_t*>(buffers[buffer].base);
            work[i].words = buffers[buffer].count * 512;
        }
        auto& owner = grouped ? *owners[i % 2] : process::kernel_process();
        tasks[i] = thread::create_suspended(owner, compute, &work[i]);
        const uint64_t initial = kind == 4 && i >= cpus ? 1 : mask;
        if (kind == 5)
            require(tasks[i] && thread::initial_weight(*tasks[i], 1024u << i));
        require(tasks[i] && thread::set_affinity(*tasks[i], initial) && thread::start(*tasks[i]));
    }
    counters(before);
    const auto begin = clock::now();
    end = begin + (kind == 5 || kind == 6 ? 1000000000 : grouped ? 400000000 : duration);
    {
        x86::IrqGuard guard;
        gate.signal(); // Publishes the immutable common deadline before workers run.
        if (kind == 4)
            // Each CPU has pinned compute; additional workers are initially
            // owned by CPU 0. Broaden only after publication, avoiding ordinary
            // least-load wake placement. Balance must occur during execution.
            for (unsigned i = cpus; i < count; ++i)
                require(thread::set_affinity(*tasks[i], work[i].allowed));
    }
    for (unsigned i = 0; i < count; ++i)
        finish(*tasks[i], results[i]);
    const auto elapsed = clock::now() - begin;
    counters(after);
    // Reclaim and print only after snapshots; neither operation is measured.
    for (unsigned i = 0; i < count; ++i)
        require(thread::reap(*tasks[i]));
    print_counters(name, sample, before, after);
    console::printf(color, "sched-case name=%s sample=%u tasks=%u elapsed_ns=%u\n", name,
                    uint64_t(sample), uint64_t(count), elapsed);
    for (unsigned i = 0; i < count; ++i) {
        print(name, sample, i, work[i].operations, results[i]);
        require(work[i].operations && work[i].checksum && work[i].visited);
    }
    if (grouped) {
        for (auto& buffer : buffers)
            if (buffer.base)
                require(memory::free_pages(buffer));
        for (auto* owner : owners)
            require(process::destroy(*owner));
    }
}

struct Ping {
    thread::WaitQueue queues[2];
    thread::Completion start;
    unsigned turn = 0;
    uint64_t sent = 0;

    struct Side {
        Ping* ping;
        unsigned index, cpu;
        uint64_t latency[128]{};
    } sides[2];
};

void ping_worker(void* pointer) {
    auto& side = *static_cast<Ping::Side*>(pointer);
    auto& ping = *side.ping;
    require(ping.start.wait() == thread::WaitResult::ready);
    for (unsigned i = 0; i < 128; ++i) {
        require(ping.queues[side.index].wait(
                    [](void* p) {
                        auto& s = *static_cast<Ping::Side*>(p);
                        return __atomic_load_n(&s.ping->turn, __ATOMIC_ACQUIRE) == s.index;
                    },
                    &side) == thread::WaitResult::ready);
        require(x86::current_cpu().id.value == side.cpu);
        const auto now = clock::now();
        require(now >= ping.sent);
        side.latency[i] = now - ping.sent;
        ping.sent = clock::now();
        __atomic_store_n(&ping.turn, 1 - side.index, __ATOMIC_RELEASE);
        ping.queues[1 - side.index].wake_one();
    }
}

void handoff(const char* name, unsigned target, unsigned sample) {
    Ping ping;
    thread::Thread* tasks[2];
    thread::RunStatistics results[2];
    for (unsigned i = 0; i < 2; ++i) {
        ping.sides[i].ping = &ping;
        ping.sides[i].index = i;
        ping.sides[i].cpu = i ? target : 0;
        tasks[i] = thread::create(ping_worker, &ping.sides[i], {ping.sides[i].cpu});
        require(tasks[i]);
    }
    thread::SchedulerStatistics before[x86::max_cpus], after[x86::max_cpus];
    counters(before);
    ping.sent = clock::now();
    ping.start.signal();
    for (unsigned i = 0; i < 2; ++i)
        finish(*tasks[i], results[i]);
    counters(after);
    for (unsigned i = 0; i < 2; ++i)
        require(thread::reap(*tasks[i]));
    print_counters(name, sample, before, after);
    console::printf(color, "sched-case name=%s sample=%u tasks=2 target=%u\n", name,
                    uint64_t(sample), uint64_t(target));
    for (unsigned i = 0; i < 2; ++i) {
        print(name, sample, i, 128, results[i]);
        // The first rendezvous includes startup. Retain raw subsequent handoffs.
        for (unsigned n = 1; n < 128; ++n)
            console::printf(color, "sched-latency name=%s sample=%u task=%u ns=%u\n", name,
                            uint64_t(sample), uint64_t(i), ping.sides[i].latency[n]);
    }
}

#if TUNIX_SCHED_EXTENDED
struct FanIn {
    thread::Completion gate;
    thread::WaitQueue incoming;
    unsigned consumed[x86::max_cpus]{};

    struct Producer {
        FanIn* owner = nullptr;
        unsigned index = 0, sequence = 0;
        uint64_t sent = 0, latency[128]{};
        thread::WaitQueue acknowledged;
    } producers[x86::max_cpus];
};

void produce(void* pointer) {
    auto& p = *static_cast<FanIn::Producer*>(pointer);
    require(p.owner->gate.wait() == thread::WaitResult::ready);
    for (unsigned n = 1; n <= 128; ++n) {
        p.sent = clock::now();
        __atomic_store_n(&p.sequence, n, __ATOMIC_RELEASE);
        p.owner->incoming.wake_one();
        require(p.acknowledged.wait(
                    [](void* pointer) {
                        auto& p = *static_cast<FanIn::Producer*>(pointer);
                        return __atomic_load_n(&p.owner->consumed[p.index], __ATOMIC_ACQUIRE) ==
                               __atomic_load_n(&p.sequence, __ATOMIC_RELAXED);
                    },
                    &p) == thread::WaitResult::ready);
    }
}

void consume(void* pointer) {
    auto& fan = *static_cast<FanIn*>(pointer);
    require(fan.gate.wait() == thread::WaitResult::ready);
    unsigned done = 0;
    while (done < smp::online_count() * 128) {
        require(fan.incoming.wait(
                    [](void* pointer) {
                        auto& f = *static_cast<FanIn*>(pointer);
                        for (unsigned i = 0; i < smp::online_count(); ++i)
                            if (__atomic_load_n(&f.producers[i].sequence, __ATOMIC_ACQUIRE) !=
                                __atomic_load_n(&f.consumed[i], __ATOMIC_RELAXED))
                                return true;
                        return false;
                    },
                    &fan) == thread::WaitResult::ready);
        for (unsigned i = 0; i < smp::online_count(); ++i) {
            auto& p = fan.producers[i];
            const auto sequence = __atomic_load_n(&p.sequence, __ATOMIC_ACQUIRE);
            if (sequence == __atomic_load_n(&fan.consumed[i], __ATOMIC_RELAXED))
                continue;
            p.latency[sequence - 1] = clock::now() - p.sent;
            __atomic_store_n(&fan.consumed[i], sequence, __ATOMIC_RELEASE);
            ++done;
            p.acknowledged.wake_one();
        }
    }
}

void fan_in(unsigned sample) {
    const auto allocation = memory::allocate_pages((sizeof(FanIn) + 4095) / 4096);
    require(allocation.base);
    auto& fan = *new (allocation.base) FanIn;
    thread::Thread* tasks[x86::max_cpus + 1];
    thread::RunStatistics results[x86::max_cpus + 1];
    const auto cpus = smp::online_count();
    for (unsigned i = 0; i < cpus; ++i) {
        auto& p = fan.producers[i];
        p.owner = &fan;
        p.index = i;
        tasks[i] = thread::create(produce, &p, {(i + 1) % cpus});
        require(tasks[i]);
    }
    tasks[cpus] = thread::create(consume, &fan, {0});
    require(tasks[cpus]);
    thread::SchedulerStatistics before[x86::max_cpus], after[x86::max_cpus];
    counters(before);
    fan.gate.signal();
    for (unsigned i = 0; i <= cpus; ++i)
        finish(*tasks[i], results[i]);
    counters(after);
    for (unsigned i = 0; i <= cpus; ++i)
        require(thread::reap(*tasks[i]));
    print_counters("fan-in", sample, before, after);
    console::printf(color, "sched-case name=fan-in sample=%u tasks=%u\n", uint64_t(sample),
                    uint64_t(cpus + 1));
    for (unsigned i = 0; i <= cpus; ++i) {
        print("fan-in", sample, i, i == cpus ? cpus * 128 : 128, results[i]);
        if (i == cpus)
            continue;
        require(fan.consumed[i] == 128);
        for (unsigned n = 1; n < 128; ++n)
            console::printf(color, "sched-latency name=fan-in sample=%u task=%u ns=%u\n",
                            uint64_t(sample), uint64_t(i), fan.producers[i].latency[n]);
    }
    fan.~FanIn();
    require(memory::free_pages(allocation));
}
#endif

void run(void*) {
    console::write("sched-bench: placement checkpoint\n");
    require(thread::sleep_until(clock::now() + 1000000000));
#if TUNIX_SCHED_SHARED
    constexpr auto policy = "eevdf-shared";
#elif TUNIX_SCHED_EEVDF
    constexpr auto policy = TUNIX_SCHED_LLC_ASSIST ? "eevdf-llc" : "eevdf-local";
#else
    constexpr auto policy = "fifo";
#endif
    console::printf(
        color,
        "sched-bench-config policy=%s cpus=%u samples=%u warmup=1 protect_ns=%u topology=%u group_llc=%u extended=%u streaming_seq=1\n",
        policy, uint64_t(smp::online_count()), uint64_t(repetitions - 1),
        uint64_t((TUNIX_SCHED_EEVDF || TUNIX_SCHED_SHARED) ? TUNIX_SCHED_PROTECT_NS : 0),
        uint64_t(TUNIX_SCHED_TOPOLOGY), uint64_t(TUNIX_SCHED_GROUP_LLC),
        uint64_t(TUNIX_SCHED_EXTENDED));
    unsigned same = UINT32_MAX, other = UINT32_MAX;
    const auto first = x86::topology::get(0);
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        const auto group = x86::topology::get(cpu);
        console::printf(color, "sched-topology cpu=%u siblings=%x llc=%x known=%u\n", uint64_t(cpu),
                        group.siblings, group.llc, uint64_t(group.cache_known));
        if (!cpu || !first.cache_known || !group.cache_known)
            continue;
        if ((first.llc & (1ull << cpu)) && !(first.siblings & (1ull << cpu)))
            same = cpu;
        if (!(first.llc & (1ull << cpu)))
            other = cpu;
    }
    for (unsigned sample = 0; sample < repetitions; ++sample) {
        load("pinned", 0, sample);
        load("balanced", 1, sample);
        load("floating", 2, sample);
        load("imbalanced", 4, sample);
        load("sleeper", 3, sample);
#if TUNIX_SCHED_EXTENDED
#if TUNIX_SCHED_EEVDF || TUNIX_SCHED_SHARED
        load("weighted", 5, sample);
#endif
        load("sustained", 6, sample);
        load("group-shared", 7, sample);
        load("streaming", 8, sample);
        load("affinity-churn", 9, sample);
        fan_in(sample);
#endif
        handoff("same-cpu", 0, sample);
        if (same != UINT32_MAX)
            handoff("same-llc", same, sample);
        if (other != UINT32_MAX)
            handoff("cross-llc", other, sample);
    }
}
}

bool scheduler_benchmark() {
    auto* task = thread::create(run, nullptr, {0});
    if (!task)
        return false;
    x86::enable_interrupts();
    const auto limit = clock::reference_now() + 120000000000ull;
    while (!thread::finished(*task) && clock::reference_now() < limit)
        if (!thread::run_one())
            x86::pause();
    x86::disable_interrupts();
    if (!thread::finished(*task) || !thread::reap(*task))
        return false;
    console::write("sched-bench: passed\n");
    return true;
}
}
