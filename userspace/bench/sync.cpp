// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <semaphore.h>
#include <tunix/sync.h>
#if TUNIX_PERF_TESTS
namespace {
constexpr unsigned iterations = 4096, warmups = 2, samples = 9, maximum_threads = 16;
constexpr unsigned robust_case = 8;
constexpr unsigned ceiling_case = 9, inherit_single = 10, inherit_independent = 11,
                   inherit_shared = 12, inherit_disjoint_pages = 13;

struct alignas(256) Cell {
    pthread_mutex_t mutex;
    uint64_t value;
} cells[maximum_threads];

struct alignas(4096) PageCell {
    Cell cell;
} page_cells[2];

struct alignas(64) Worker {
    sem_t start;
    unsigned id;
    uint64_t begin, end;
    tunix_sync_stats stats;
    tunix_thread_stats execution_before, execution_after;
    uint64_t latencies[iterations / 64];
} workers[maximum_threads];

sem_t done, handoff[2];
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
unsigned turn, kind;
uint64_t protected_value, frequency;
const char* names[] = {"shared",
                       "critical-work",
                       "independent-256",
                       "striped-256",
                       "cond-pingpong",
                       "sem-pingpong",
                       "rw-mixed",
                       "paired-256",
                       "robust-uncontended",
                       "ceiling-uncontended",
                       "inherit-uncontended",
                       "inherit-independent",
                       "inherit-shared",
                       "inherit-disjoint-pages"};
const char* modes[] = {"auto", "park", "pause", "mwaitx", "waitpkg"};

void check(bool ok) {
    if (!ok) {
        const char text[] = "sync-bench: FAILED\n";
        write(2, text, sizeof(text) - 1);
        _exit(96);
    }
}

struct Line {
    char buffer[1024];
    unsigned length = 0;

    void text(const char* s) {
        while (*s)
            buffer[length++] = *s++;
    }

    void number(uint64_t value) {
        char reversed[24];
        unsigned n = 0;
        do {
            reversed[n++] = '0' + value % 10;
            value /= 10;
        } while (value);
        while (n)
            buffer[length++] = reversed[--n];
    }

    void field(const char* name, uint64_t value) {
        text(" ");
        text(name);
        text("=");
        number(value);
    }

    void finish() {
        text("\n");
        check(write(1, buffer, length) == length);
    }
};

uint64_t now() {
    timespec value;
    check(!clock_gettime(CLOCK_MONOTONIC, &value));
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

uint64_t stamp(unsigned& cpu) {
    uint32_t low, high;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
    return uint64_t(high) << 32 | low;
}

void work() {
    uint64_t x = 1;
    for (unsigned j = 0; j < 64; ++j)
        asm volatile("imul $33,%0,%0" : "+r"(x));
}

Cell& mutex_cell(unsigned index) {
    return kind == inherit_disjoint_pages ? page_cells[index].cell : cells[index];
}

void operation(Worker& w, unsigned i) {
    if (kind <= 3 || kind == 7 || kind >= robust_case) {
        unsigned index =
            kind == 7 ? w.id / 2
            : (kind == 2 || kind == inherit_independent || kind == inherit_disjoint_pages) ? w.id
            : kind == 3 ? ((i * 13 + w.id * 7) % 16)
                        : 0;
        auto& cell = mutex_cell(index);
        check(!pthread_mutex_lock(&cell.mutex));
        ++cell.value;
        if (kind == 1 || kind == 7)
            work();
        check(!pthread_mutex_unlock(&cell.mutex));
    } else if (kind == 4) {
        check(!pthread_mutex_lock(&mutex));
        while (turn != w.id)
            check(!pthread_cond_wait(&condition, &mutex));
        turn = 1 - w.id;
        check(!pthread_cond_signal(&condition));
        check(!pthread_mutex_unlock(&mutex));
    } else if (kind == 5) {
        check(!sem_wait(&handoff[w.id]));
        check(!sem_post(&handoff[1 - w.id]));
    } else {
        const bool writer = ((i + w.id) & 7) == 0;
        check(!(writer ? pthread_rwlock_wrlock(&rw) : pthread_rwlock_rdlock(&rw)));
        if (writer)
            ++protected_value;
        else
            asm volatile("" : : "r"(protected_value) : "memory");
        check(!pthread_rwlock_unlock(&rw));
    }
}

void* run(void* pointer) {
    auto& w = *static_cast<Worker*>(pointer);
    for (unsigned round = 0; round < warmups + samples; ++round) {
        check(!sem_wait(&w.start));
        tunix_sync_get_stats(&w.stats, 1);
        check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&w.execution_before),
                              0, 0, 0, 0));
        w.begin = now();
        for (unsigned i = 0; i < iterations; ++i) {
            if (frequency && i % 64 == 0) {
                unsigned before_cpu, after_cpu;
                const auto before = stamp(before_cpu);
                operation(w, i);
                const auto after = stamp(after_cpu);
                // Exclude samples that cross CPUs even with a qualified TSC.
                w.latencies[i / 64] =
                    before_cpu == after_cpu && after >= before ? after - before : 0;
            } else
                operation(w, i);
        }
        w.end = now();
        check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&w.execution_after), 0,
                              0, 0, 0));
        tunix_sync_get_stats(&w.stats, 0);
        check(!sem_post(&done));
    }
    return nullptr;
}

void sort(uint64_t* values, unsigned size) {
    for (unsigned i = 1; i < size; ++i) {
        auto value = values[i];
        unsigned j = i;
        while (j && values[j - 1] > value) {
            values[j] = values[j - 1];
            --j;
        }
        values[j] = value;
    }
}

void benchmark(int mode, unsigned workload, unsigned threads) {
    kind = workload;
    const unsigned configured = kind < robust_case ? 0
                                : (kind == inherit_independent || kind == inherit_disjoint_pages)
                                    ? threads
                                    : 1;
    if (configured) {
        pthread_mutexattr_t attributes;
        check(!pthread_mutexattr_init(&attributes));
        if (kind == robust_case)
            check(!pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST));
        else
            check(!pthread_mutexattr_setprotocol(
                &attributes, kind == ceiling_case ? PTHREAD_PRIO_PROTECT : PTHREAD_PRIO_INHERIT));
        for (unsigned i = 0; i < configured; ++i)
            check(!pthread_mutex_init(&mutex_cell(i).mutex, &attributes));
        check(!pthread_mutexattr_destroy(&attributes));
    }
    pthread_t ids[maximum_threads];
    check(!sem_init(&done, 0, 0));
    check(!sem_init(&handoff[0], 0, 1) && !sem_init(&handoff[1], 0, 0));
    for (unsigned i = 0; i < threads; ++i) {
        auto& w = workers[i];
        w.id = i;
        check(!sem_init(&w.start, 0, 0));
        check(!pthread_create(ids + i, nullptr, run, &w));
    }
    for (unsigned round = 0; round < warmups + samples; ++round) {
        for (auto& cell : cells)
            cell.value = 0;
        for (auto& page : page_cells)
            page.cell.value = 0;
        protected_value = turn = 0;
        tunix_futex_stats before{}, after{};
        check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_FUTEX_STATS, uintptr_t(&before), 0, 0, 0, 0));
        for (unsigned i = 0; i < threads; ++i)
            check(!sem_post(&workers[i].start));
        for (unsigned i = 0; i < threads; ++i)
            check(!sem_wait(&done));
        check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_FUTEX_STATS, uintptr_t(&after), 0, 0, 0, 0));
        uint64_t begin = UINT64_MAX, end = 0, total = 0;
        tunix_sync_stats sum{};
        tunix_thread_stats execution{};
        uint64_t latencies[maximum_threads * iterations / 64];
        unsigned latency_count = 0;
        for (unsigned i = 0; i < threads; ++i) {
            const auto& w = workers[i];
            if (w.begin < begin)
                begin = w.begin;
            if (w.end > end)
                end = w.end;
            execution.scheduled_ns +=
                w.execution_after.scheduled_ns - w.execution_before.scheduled_ns;
            execution.dispatches += w.execution_after.dispatches - w.execution_before.dispatches;
            execution.preemptions += w.execution_after.preemptions - w.execution_before.preemptions;
            execution.migrations += w.execution_after.migrations - w.execution_before.migrations;
            execution.parks += w.execution_after.parks - w.execution_before.parks;
            sum.waits += w.stats.waits;
            sum.wakes += w.stats.wakes;
            sum.pauses += w.stats.pauses;
            sum.hardware_attempts += w.stats.hardware_attempts;
            for (auto value : w.latencies)
                if (value)
                    latencies[latency_count++] = value;
        }
        for (const auto& cell : cells)
            total += cell.value;
        for (const auto& page : page_cells)
            total += page.cell.value;
        if (kind <= 3 || kind == 7 || kind >= robust_case)
            check(total == uint64_t(iterations) * threads);
        if (kind == robust_case)
            check(!sum.waits && !sum.wakes);
        if (kind == 6)
            check(protected_value == uint64_t(iterations / 8) * threads);
        if (round < warmups)
            continue;
        sort(latencies, latency_count);
        Line line;
        line.text("sync-bench mode=");
        line.text(modes[mode]);
        line.text(" case=");
        line.text(names[kind]);
        line.field("threads", threads);
        line.field("sample", round - warmups);
        line.field("ns", end - begin);
        line.field("ops", uint64_t(iterations) * threads);
        line.field("scheduled_ns", execution.scheduled_ns);
        line.field("dispatches", execution.dispatches);
        line.field("preemptions", execution.preemptions);
        line.field("migrations", execution.migrations);
        line.field("parks", execution.parks);
        line.field("waits", sum.waits);
        line.field("wakes", sum.wakes);
        line.field("hardware", sum.hardware_attempts);
        line.field("pauses", sum.pauses);
        line.field("admissions", after.admissions - before.admissions);
        line.field("scanned", after.scanned - before.scanned);
        line.field("matched", after.matched - before.matched);
        line.field("latency_samples", latency_count);
        if (latency_count) {
            line.field("p50_ns", latencies[(latency_count - 1) / 2] * 1000000000 / frequency);
            line.field("p95_ns",
                       latencies[(latency_count - 1) * 95 / 100] * 1000000000 / frequency);
            line.field("p99_ns",
                       latencies[(latency_count - 1) * 99 / 100] * 1000000000 / frequency);
        }
        line.finish();
    }
    for (unsigned i = 0; i < threads; ++i) {
        check(!pthread_join(ids[i], nullptr));
        check(!sem_destroy(&workers[i].start));
    }
    check(!sem_destroy(&done) && !sem_destroy(&handoff[0]) && !sem_destroy(&handoff[1]));
    for (unsigned i = 0; i < configured; ++i)
        check(!pthread_mutex_destroy(&mutex_cell(i).mutex) &&
              !pthread_mutex_init(&mutex_cell(i).mutex, nullptr));
}

__thread volatile uint64_t tls_word;

void* empty_thread(void* value) {
    return value;
}

void lifecycle_benchmarks() {
    tunix_sync_set_wait(TUNIX_SYNC_AUTO);
    pthread_t t;
    check(!pthread_create(&t, nullptr, empty_thread, nullptr) && !pthread_join(t, nullptr));
    tunix_runtime_stats baseline{};
    tunix_thread_runtime_stats(&baseline);
    pthread_attr_t attr;
    check(!pthread_attr_init(&attr) &&
          !pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED));
    pthread_key_t key;
    check(!pthread_key_create(&key, nullptr) &&
          !pthread_setspecific(key, reinterpret_cast<void*>(17)));
    const char* cases[] = {"create-join", "create-detach-reclaim", "compiler-tls", "key-tls"};
    for (unsigned kind = 0; kind < 4; ++kind) {
        const unsigned operations = kind < 2 ? 32 : 100000;
        for (unsigned round = 0; round < warmups + samples; ++round) {
            uint64_t operation_ns[32]{};
            const auto begin = now();
            for (unsigned i = 0; i < operations; ++i) {
                if (kind < 2) {
                    const auto operation_start = now();
                    check(!pthread_create(&t, kind ? &attr : nullptr, empty_thread, nullptr));
                    if (!kind)
                        check(!pthread_join(t, nullptr));
                    operation_ns[i] = now() - operation_start;
                } else if (kind == 2) {
                    uint64_t value = tls_word;
                    asm volatile("" : "+r"(value));
                    tls_word = value + 1;
                } else {
                    auto* value = pthread_getspecific(key);
                    asm volatile("" : : "r"(value) : "memory");
                    check(value == reinterpret_cast<void*>(17));
                }
            }
            const auto completed = now();
            tunix_runtime_stats runtime{};
            tunix_thread_runtime_stats(&runtime);
            const auto deadline = completed + 2000000000;
            while (runtime.mapped_bytes != baseline.mapped_bytes || runtime.live_threads != 1) {
                check(now() < deadline);
                const timespec pause{0, 100000};
                nanosleep(&pause, nullptr);
                tunix_thread_runtime_stats(&runtime);
            }
            const auto end = now();
            if (round < warmups)
                continue;
            Line line;
            line.text("runtime-bench case=");
            line.text(cases[kind]);
            line.field("sample", round - warmups);
            line.field("ops", operations);
            line.field("ns", completed - begin);
            line.field("reclaim_ns", kind == 1 ? end - completed : 0);
            if (kind < 2) {
                sort(operation_ns, 32);
                line.field("p50_ns", operation_ns[15]);
                line.field("p95_ns", operation_ns[29]);
                line.field("p99_ns", operation_ns[30]);
                line.field("max_ns", operation_ns[31]);
            }
            line.field("mapped_bytes", runtime.mapped_bytes);
            line.field("peak_mapped_bytes", runtime.peak_mapped_bytes);
            line.field("live_threads", runtime.live_threads);
            line.field("peak_live_threads", runtime.peak_live_threads);
            line.finish();
        }
    }
    check(!pthread_key_delete(key) && !pthread_attr_destroy(&attr));
}
}

extern "C" void sync_benchmarks() {
    // The host runner pauses here to move late QEMU helpers off vCPU cores.
    // Missing this window is a runner failure, never partially pinned evidence.
    const char checkpoint[] = "sync-bench: placement checkpoint\n";
    check(write(1, checkpoint, sizeof(checkpoint) - 1) == sizeof(checkpoint) - 1);
    const timespec placement_delay{1, 0};
    check(!nanosleep(&placement_delay, nullptr));
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0));
    frequency = info.tsc_hz;
    Line configuration;
    configuration.text("sync-bench-config");
    configuration.field("cpus", info.cpus);
    configuration.field("tsc_hz", frequency);
    configuration.field("cpuid", info.features);
    configuration.field("usable", tunix_sync_usable_waits());
    configuration.field("warmups", warmups);
    configuration.field("samples", samples);
    configuration.field("iterations", iterations);
    configuration.field("interleaved_modes", 1);
    configuration.finish();
    const int hardware =
        tunix_sync_usable_waits() & TU_WAIT_MWAITX ? TUNIX_SYNC_MWAITX : TUNIX_SYNC_WAITPKG;
    check(info.cpus >= 2 && !tunix_sync_set_wait(hardware));
    const int backends[]{TUNIX_SYNC_AUTO, hardware};
    for (unsigned threads = 1; threads <= maximum_threads; threads *= 2) {
        for (unsigned workload = 0; workload <= robust_case; ++workload) {
            if ((workload == 4 || workload == 5) && threads != 2)
                continue;
            if (workload == robust_case && threads != 1)
                continue;
            if (threads == 1 && workload != 0 && workload != 6 && workload != robust_case)
                continue;
            // Compare the same workload adjacently and rotate the first mode
            // across cases so that AUTO does not always run first.
            for (unsigned offset = 0; offset < 2; ++offset) {
                const auto mode = backends[(threads + workload + offset) % 2];
                check(!tunix_sync_set_wait(mode));
                benchmark(mode, workload, threads);
            }
        }
    }
    if (sched_get_priority_max(SCHED_FIFO) > 0) {
        check(!tunix_sync_set_wait(TUNIX_SYNC_AUTO));
        benchmark(TUNIX_SYNC_AUTO, ceiling_case, 1);
        benchmark(TUNIX_SYNC_AUTO, inherit_single, 1);
        if (info.cpus >= 2) {
            benchmark(TUNIX_SYNC_AUTO, inherit_independent, 2);
            benchmark(TUNIX_SYNC_AUTO, inherit_shared, 2);
            benchmark(TUNIX_SYNC_AUTO, inherit_disjoint_pages, 2);
        }
    }
    lifecycle_benchmarks();
    const char passed[] = "userspace: synchronization benchmarks passed\n";
    write(1, passed, sizeof(passed) - 1);
}
#endif
