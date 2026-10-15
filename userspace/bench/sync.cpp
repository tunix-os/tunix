#include <pthread.h>
#include <semaphore.h>
#include <tunix/sync.h>
#if TUNIX_PERF_TESTS
namespace {
constexpr unsigned iterations = 4096, warmups = 2, samples = 9, maximum_threads = 16;

struct alignas(256) Cell {
    pthread_mutex_t mutex;
    uint64_t value;
} cells[maximum_threads];

struct alignas(64) Worker {
    sem_t start;
    unsigned id;
    uint64_t begin, end;
    tunix_sync_stats stats;
    uint64_t latencies[iterations / 64];
} workers[maximum_threads];

sem_t done, handoff[2];
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
unsigned turn, kind;
uint64_t protected_value, frequency;
const char* names[] = {"shared",        "critical-work", "independent-256", "striped-256",
                       "cond-pingpong", "sem-pingpong",  "rw-mixed",        "paired-256"};
const char* modes[] = {"auto", "park", "pause", "mwaitx", "waitpkg"};

void check(bool ok) {
    if (!ok) {
        const char text[] = "sync-bench: FAILED\n";
        write(2, text, sizeof(text) - 1);
        _exit(96);
    }
}

struct Line {
    char buffer[512];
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

void operation(Worker& w, unsigned i) {
    if (kind <= 3 || kind == 7) {
        unsigned index = kind == 7   ? w.id / 2
                         : kind == 2 ? w.id
                         : kind == 3 ? ((i * 13 + w.id * 7) % 16)
                                     : 0;
        auto& cell = cells[index];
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
        uint64_t latencies[maximum_threads * iterations / 64];
        unsigned latency_count = 0;
        for (unsigned i = 0; i < threads; ++i) {
            const auto& w = workers[i];
            if (w.begin < begin)
                begin = w.begin;
            if (w.end > end)
                end = w.end;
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
        if (kind <= 3 || kind == 7)
            check(total == uint64_t(iterations) * threads);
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
}
}

extern "C" void sync_benchmarks() {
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
    configuration.finish();
    for (int mode = TUNIX_SYNC_AUTO; mode <= TUNIX_SYNC_WAITPKG; ++mode) {
        if (tunix_sync_set_wait(mode)) {
            Line unavailable;
            unavailable.text("sync-bench-unavailable mode=");
            unavailable.text(modes[mode]);
            unavailable.finish();
            continue;
        }
        for (unsigned threads = 1; threads <= maximum_threads; threads *= 2) {
            for (unsigned workload = 0; workload <= 7; ++workload) {
                if ((workload == 4 || workload == 5) && threads != 2)
                    continue;
                if (threads == 1 && workload != 0 && workload != 6)
                    continue;
                benchmark(mode, workload, threads);
            }
        }
    }
    tunix_sync_set_wait(TUNIX_SYNC_AUTO);
    const char passed[] = "userspace: synchronization benchmarks passed\n";
    write(1, passed, sizeof(passed) - 1);
}
#endif
