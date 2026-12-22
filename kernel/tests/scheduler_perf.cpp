// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_bitmap.hpp>
#include <kernel/performance.hpp>
#include <kernel/tuning.hpp>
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

// One benchmark coordinator runs these cases sequentially. Each case overwrites
// its active rows before reading them. Keep the max-CPU snapshots off its stack.
OwnedArray<thread::RunStatistics> results;
OwnedArray<thread::SchedulerStatistics> before, after;
OwnedArray<x86::CpuBitmap> singleton;
x86::CpuBitmap all_cpus;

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
    const x86::CpuBitmap* allowed = nullptr;
    bool visited = false;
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
            require(w.allowed->contains(x86::current_cpu().id.value));
            w.visited = true;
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
            require(thread::set_affinity(*thread::current(), singleton[target]));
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
    OwnedArray<thread::Thread*> tasks;
    OwnedArray<Work> work;
    require(tasks.allocate(count) && work.allocate(count));
    thread::Completion gate;
    uint64_t end = 0;
    process::Process* owners[2]{};
    OwnedArray<memory::PageAllocation> buffers;
    const bool grouped = kind == 7 || kind == 8;
    if (grouped) {
        require(buffers.allocate(kind == 7 ? 2 : count));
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
            if (!(x86::topology::get(0, cpu / 64).llc & (1ull << (cpu % 64)))) {
                remote = cpu;
                break;
            }
        for (unsigned i = 0; i < 4; ++i) {
            const auto group = i / 2, cpu = group ? remote : 0;
            warm[i] = {&ready, &warm_end, 0, i + 1ull, &singleton[cpu]};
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
        const auto& mask = kind == 2 || kind >= 6 || (kind == 4 && i >= cpus)
                               ? all_cpus
                               : singleton[kind == 1 || kind == 4 ? i % cpus : 0];
        work[i] = {&gate, &end, 0, i + 1ull, &mask, false, kind == 3 && i == 0};
        work[i].churn = kind == 9;
        work[i].streaming = kind == 8;
        if (grouped) {
            const auto buffer = kind == 7 ? i % 2 : i;
            work[i].buffer = static_cast<const uint64_t*>(buffers[buffer].base);
            work[i].words = buffers[buffer].count * 512;
        }
        auto& owner = grouped ? *owners[i % 2] : process::kernel_process();
        tasks[i] = thread::create_suspended(owner, compute, &work[i]);
        const auto& initial = kind == 4 && i >= cpus ? singleton[0] : mask;
        if (kind == 5)
            require(tasks[i] && thread::initial_weight(*tasks[i], 1024u << i));
        require(tasks[i] && thread::set_affinity(*tasks[i], initial) && thread::start(*tasks[i]));
    }
    counters(before.data);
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
                require(thread::set_affinity(*tasks[i], *work[i].allowed));
    }
    for (unsigned i = 0; i < count; ++i)
        finish(*tasks[i], results[i]);
    const auto elapsed = clock::now() - begin;
    counters(after.data);
    // Reclaim and print only after snapshots; neither operation is measured.
    for (unsigned i = 0; i < count; ++i)
        require(thread::reap(*tasks[i]));
    print_counters(name, sample, before.data, after.data);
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
    for (unsigned i = 0; i < 2; ++i) {
        ping.sides[i].ping = &ping;
        ping.sides[i].index = i;
        ping.sides[i].cpu = i ? target : 0;
        tasks[i] = thread::create(ping_worker, &ping.sides[i], {ping.sides[i].cpu});
        require(tasks[i]);
    }
    counters(before.data);
    ping.sent = clock::now();
    ping.start.signal();
    for (unsigned i = 0; i < 2; ++i)
        finish(*tasks[i], results[i]);
    counters(after.data);
    for (unsigned i = 0; i < 2; ++i)
        require(thread::reap(*tasks[i]));
    print_counters(name, sample, before.data, after.data);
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
    OwnedArray<unsigned> consumed;

    struct Producer {
        FanIn* owner = nullptr;
        unsigned index = 0, sequence = 0;
        uint64_t sent = 0, latency[128]{};
        thread::WaitQueue acknowledged;
    };

    OwnedArray<Producer> producers;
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
    OwnedArray<thread::Thread*> tasks;
    const auto cpus = smp::online_count();
    require(tasks.allocate(size_t(cpus) + 1) && fan.producers.allocate(cpus) &&
            fan.consumed.allocate(cpus));
    for (unsigned i = 0; i < cpus; ++i) {
        auto& p = fan.producers[i];
        p.owner = &fan;
        p.index = i;
        tasks[i] = thread::create(produce, &p, {(i + 1) % cpus});
        require(tasks[i]);
    }
    tasks[cpus] = thread::create(consume, &fan, {0});
    require(tasks[cpus]);
    counters(before.data);
    fan.gate.signal();
    for (unsigned i = 0; i <= cpus; ++i)
        finish(*tasks[i], results[i]);
    counters(after.data);
    for (unsigned i = 0; i <= cpus; ++i)
        require(thread::reap(*tasks[i]));
    print_counters("fan-in", sample, before.data, after.data);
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

#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_EXTENDED
// Keep the coordinator on CPU 0 until both source siblings are executing.
// Once it parks, either worker may use CPU 0 and neither yields voluntarily.
struct SpreadWork {
    unsigned source;
    uint64_t release, first, operations, checksum;
    bool ready;
};

void spread_worker(void* arg) {
    auto& w = *static_cast<SpreadWork*>(arg);
    x86::CpuBitmap allowed;
    require(allowed.configure(smp::online_count()));
    allowed.set(0);
    allowed.set(w.source);
    require(thread::set_affinity(*thread::current(), allowed));
    __atomic_store_n(&w.ready, true, __ATOMIC_RELEASE);
    uint64_t start;
    while (!(start = __atomic_load_n(&w.release, __ATOMIC_ACQUIRE)))
        x86::pause();
    uint64_t sum = 1;
    while (clock::now() < start + duration) {
        if (!w.first && !x86::current_cpu().id.value)
            w.first = clock::now() - start;
        for (unsigned i = 0; i < 256; ++i) {
            sum ^= sum << 13;
            sum ^= sum >> 7;
            sum ^= sum << 17;
        }
        w.operations += 256;
    }
    w.checksum = sum;
}

void spread(unsigned mode, unsigned sample, unsigned a, unsigned b, bool periodic) {
    tunix_sysctl_request r{};
    r.version = TUNIX_SYSCTL_VERSION;
    r.bytes = sizeof(r);
    r.operation = TU_SYSCTL_WRITE;
    __builtin_memcpy(r.name, "kern.sched.smt", sizeof("kern.sched.smt"));
    r.value = mode;
    require(!tuning::control(r));
    SpreadWork work[2]{};
    thread::Thread* tasks[2];
    for (unsigned i = 0; i < 2; ++i) {
        work[i].source = i ? b : a;
        tasks[i] = thread::create(spread_worker, &work[i], {work[i].source});
        require(tasks[i]);
    }
    auto timeout = clock::now() + 1000000000;
    for (auto& w : work)
        while (!__atomic_load_n(&w.ready, __ATOMIC_ACQUIRE)) {
            require(clock::now() < timeout);
            x86::pause();
        }
    counters(before.data);
    const auto start = clock::now();
    for (auto& w : work)
        __atomic_store_n(&w.release, start, __ATOMIC_RELEASE);
    uint64_t worst = 0;
    if (periodic) {
        // A small foreground timer competes with workers for the newly free core.
        for (unsigned i = 1; i <= 20; ++i) {
            const auto deadline = start + i * 8333333ull;
            require(thread::sleep_until(deadline));
            const auto late = clock::now() - deadline;
            if (late > worst)
                worst = late;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        finish(*tasks[i], results[i]);
        require(work[i].checksum && thread::reap(*tasks[i]));
    }
    counters(after.data);
    uint64_t ipis = 0;
    for (unsigned i = 0; i < smp::online_count(); ++i)
        ipis += after[i].remote_ipis - before[i].remote_ipis;
    const auto x = work[0].first, y = work[1].first;
    console::printf(
        color,
        "smt-spread sample=%u mode=%u first_ns=%u ops=%u migrations=%u ipis=%u periodic=%u worst_ns=%u\n",
        uint64_t(sample), uint64_t(mode), x && y ? (x < y ? x : y) : x | y,
        work[0].operations + work[1].operations, results[0].migrations + results[1].migrations,
        ipis, uint64_t(periodic), worst);
}
#endif

#if TUNIX_SCHED_EXTENDED
// One dependent read per cache line. A shared table fits one 9950X L2;
// two distinct tables exceed it. Private trials keep the access pattern.
struct alignas(64) CacheLine {
    unsigned next;
};

constexpr unsigned table_lines = 12288;

struct alignas(64) PairWorker {
    const CacheLine* table;
    unsigned cursor;
    thread::Completion* gate;
    const uint64_t* start;
    uint64_t operations;
    unsigned first_cpu_plus_one;
};

void pair_worker(void* arg) {
    auto& w = *static_cast<PairWorker*>(arg);
    __atomic_store_n(&w.first_cpu_plus_one, x86::current_cpu().id.value + 1, __ATOMIC_RELEASE);
    if (w.gate)
        require(w.gate->wait() == thread::WaitResult::ready);
    else
        while (!__atomic_load_n(w.start, __ATOMIC_ACQUIRE))
            x86::pause();
    for (unsigned phase = 0; phase < 2; ++phase) {
        const auto end = *w.start + phase * 1000000000ull;
        uint64_t ops = 0;
        while (clock::now() < end) {
            for (unsigned i = 0; i < 256; ++i)
                w.cursor = w.table[w.cursor].next;
            ops += 256;
        }
        w.operations = ops;
    }
}

bool pair_topology() {
    if (smp::online_count() != 8)
        return false;
    for (unsigned cpu = 0; cpu < 8; ++cpu) {
        const auto t = x86::topology::get(cpu);
        if (!t.core_known || !t.cache_known || t.llc != 255 || t.siblings != (3ull << (cpu & ~1u)))
            return false;
    }
    return true;
}

void pair_trials(bool automatic) {
    process::Process* owners[4];
    for (auto& owner : owners) {
        owner = process::create_kernel("pair-benchmark");
        require(owner);
    }
    memory::PageAllocation tables[8];
    for (unsigned t = 0; t < 8; ++t) {
        tables[t] = memory::allocate_pages(table_lines * sizeof(CacheLine) / 4096);
        require(tables[t].base);
        auto* lines = static_cast<CacheLine*>(tables[t].base);
        lines[0].next = 0;
        unsigned random = 314159 + t;
        for (unsigned i = 1; i < table_lines; ++i) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            const auto prev = random % i;
            lines[i].next = lines[prev].next;
            lines[prev].next = i;
        }
    }

    for (unsigned trial = 0; trial < 16; ++trial) {
        const bool paired = (trial % 4 == 0 || trial % 4 == 3);
        const bool shared = (trial / 4) % 2 == 0;
        thread::Completion gate;
        uint64_t start = 0;
        if (automatic) {
            tunix_sysctl_request request{};
            request.version = TUNIX_SYSCTL_VERSION;
            request.bytes = sizeof(request);
            request.operation = TU_SYSCTL_WRITE;
            __builtin_memcpy(request.name, "kern.sched.smt_process",
                             sizeof("kern.sched.smt_process"));
            request.value = paired;
            require(!tuning::control(request));
        }
        PairWorker work[8]{};
        thread::Thread* tasks[8];
        // Start one anchor per core. Present the second threads in rotated
        // group order so first-fit placement does not accidentally pair them.
        constexpr unsigned order[] = {0, 2, 4, 6, 3, 5, 7, 1};
        for (unsigned n = 0; n < 8; ++n) {
            const unsigned i = automatic ? order[n] : n;
            const unsigned group = i / 2;
            // Move only the second thread of each pair to the next core.
            const auto cpu = paired || !(i & 1) ? i : (i + 2) % 8;
            work[i] = {static_cast<CacheLine*>(tables[shared ? group : i].base),
                       1723 * i,
                       automatic ? nullptr : &gate,
                       &start,
                       0,
                       0};
            if (automatic && (i & 1)) {
                tasks[i] = thread::create_suspended(*owners[group], pair_worker, &work[i]);
                require(tasks[i] && thread::set_affinity(*tasks[i], 0xaa) &&
                        thread::start(*tasks[i]));
            } else {
                tasks[i] = thread::create(*owners[group], pair_worker, &work[i], {cpu});
                require(tasks[i]);
            }
            if (automatic) {
                const auto limit = clock::now() + 1000000000;
                while (!__atomic_load_n(&work[i].first_cpu_plus_one, __ATOMIC_ACQUIRE)) {
                    require(clock::now() < limit);
                    thread::yield();
                }
            }
        }
        __atomic_store_n(&start, clock::now() + 100000000, __ATOMIC_RELEASE); // Warm each table.
        gate.signal();
        uint64_t lateness[119];
        for (unsigned i = 0; i < 119; ++i) {
            const auto due = start + (i + 1ull) * 1000000000 / 120;
            require(thread::sleep_until(due));
            const auto late = clock::now() - due;
            unsigned j = i;
            while (j && lateness[j - 1] > late) {
                lateness[j] = lateness[j - 1];
                --j;
            }
            lateness[j] = late;
        }
        uint64_t ops = 0;
        for (unsigned i = 0; i < 8; ++i) {
            finish(*tasks[i], results[i]);
            require(work[i].operations && work[i].cursor < table_lines && thread::reap(*tasks[i]));
            ops += work[i].operations;
        }
        unsigned matches = 0;
        for (unsigned i = 1; i < 8; i += 2)
            matches += work[i].first_cpu_plus_one == i + 1;
        console::printf(color,
                        "%s trial=%u paired=%u shared=%u ops=%u p99_ns=%u max_ns=%u matches=%u\n",
                        automatic ? "smt-placement" : "smt-pair", uint64_t(trial), uint64_t(paired),
                        uint64_t(shared), ops, lateness[117], lateness[118], uint64_t(matches));
    }
    for (auto& table : tables)
        require(memory::free_pages(table));
    for (auto* owner : owners)
        require(process::destroy(*owner));
}
#endif

void run(void*) {
    const auto cpus = smp::online_count();
    require(before.allocate(cpus) && after.allocate(cpus) && singleton.allocate(cpus) &&
            results.allocate(cpus < 2 ? 4 : size_t(cpus) * 2) && all_cpus.configure(cpus));
    for (unsigned i = 0; i < cpus; ++i) {
        require(singleton[i].configure(cpus));
        singleton[i].set(i);
        all_cpus.set(i);
    }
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
        "sched-bench-config policy=%s cpus=%u samples=%u warmup=1 protect_ns=%u topology=%u group_llc=%u extended=%u streaming_seq=1 smt_handoff=1 smt_spread=%u\n",
        policy, uint64_t(smp::online_count()), uint64_t(repetitions - 1),
        uint64_t((TUNIX_SCHED_EEVDF || TUNIX_SCHED_SHARED) ? TUNIX_SCHED_PROTECT_NS : 0),
        uint64_t(TUNIX_SCHED_TOPOLOGY), uint64_t(TUNIX_SCHED_GROUP_LLC),
        uint64_t(TUNIX_SCHED_EXTENDED),
        uint64_t(TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_EXTENDED));
    unsigned sibling = UINT32_MAX, same = UINT32_MAX, other = UINT32_MAX;
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        const auto first = x86::topology::get(0, cpu / 64);
        const auto group = x86::topology::get(cpu, cpu / 64);
        console::printf(color, "sched-topology cpu=%u siblings=%x llc=%x known=%u\n", uint64_t(cpu),
                        group.siblings, group.llc, uint64_t(group.cache_known));
        if (!cpu || !first.cache_known || !group.cache_known)
            continue;
        if (first.siblings & (1ull << (cpu % 64)))
            sibling = cpu;
        if ((first.llc & (1ull << (cpu % 64))) && !(first.siblings & (1ull << (cpu % 64))))
            same = cpu;
        if (!(first.llc & (1ull << (cpu % 64))))
            other = cpu;
    }
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_EXTENDED
    if (same != UINT32_MAX && sibling != UINT32_MAX) {
        unsigned twin = UINT32_MAX;
        for (unsigned i = 0; i < cpus; ++i)
            if (i != same && (x86::topology::get(same, i / 64).siblings & (1ull << (i % 64)))) {
                twin = i;
                break;
            }
        if (twin != UINT32_MAX)
            for (unsigned i = 0; i < 16; ++i)
                spread(i % 4 == 1 || i % 4 == 2 ? 2 : 1, i, same, twin, i >= 8);
        // The last control trial restores the default before the other cases.
    }
#endif
#if TUNIX_SCHED_EXTENDED
    if (pair_topology()) {
        pair_trials(false);
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_TOPOLOGY
        pair_trials(true);
#endif
    }
#endif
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
        if (sibling != UINT32_MAX)
            handoff("same-core", sibling, sample);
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
