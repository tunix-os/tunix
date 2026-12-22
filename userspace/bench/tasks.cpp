// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <sys/resource.h>
#include <tunix/sync.h>
#if TUNIX_TASK_SCALE_COUNT
namespace {
constexpr unsigned population = TUNIX_TASK_SCALE_COUNT;
__thread uint64_t local_value = 0x9274ac16;
uint32_t ready, gate, completed;
uint64_t released;

struct Sample {
    pthread_t handle;
    pid_t tid;
    uint64_t create, join, wake;
};

Sample* samples;
void check(bool value, unsigned line = __builtin_LINE());

struct Line {
    char buffer[2048];
    size_t length = 0;

    void text(const char* s) {
        while (*s)
            buffer[length++] = *s++;
    }

    void field(const char* name, uint64_t value) {
        text(" ");
        text(name);
        text("=");
        char digits[24];
        unsigned n = 0;
        do {
            digits[n++] = '0' + value % 10;
            value /= 10;
        } while (value);
        while (n)
            buffer[length++] = digits[--n];
    }

    void finish() {
        text("\n");
        write(1, buffer, length);
    }
};

void check(bool value, unsigned line) {
    if (!value) {
        Line out;
        out.text("task-scale FAILED");
        out.field("line", line);
        out.field("errno", errno);
        out.finish();
        _exit(95);
    }
}

uint64_t now() {
    timespec time;
    check(!clock_gettime(CLOCK_MONOTONIC, &time));
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

void delay(uint64_t ns) {
    timespec time{int64_t(ns / 1000000000), int64_t(ns % 1000000000)};
    check(!nanosleep(&time, nullptr));
}

void* allocate(size_t bytes) {
    auto* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED);
    return p;
}

void* worker(void* arg) {
    const auto index = uintptr_t(arg);
    check(local_value == 0x9274ac16 && pthread_self() != 0);
    local_value = index;
    samples[index].tid = gettid();
    __atomic_add_fetch(&ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&gate, __ATOMIC_ACQUIRE))
        futex(&gate, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    samples[index].wake = now() - released;
    for (unsigned i = 0; i < 4; ++i)
        sched_yield();
    check(local_value == index);
    __atomic_add_fetch(&completed, 1u, __ATOMIC_RELEASE);
    return reinterpret_cast<void*>(index + 1);
}

void* empty(void*) {
    return nullptr;
}

void sort(uint64_t* values, size_t count) {
    // In-place heap sort: bounded stack regardless of population/order.
    auto sift = [&](size_t root, size_t end) {
        while (root * 2 + 1 < end) {
            auto child = root * 2 + 1;
            if (child + 1 < end && values[child] < values[child + 1])
                ++child;
            if (values[root] >= values[child])
                break;
            auto old = values[root];
            values[root] = values[child];
            values[child] = old;
            root = child;
        }
    };
    for (size_t i = count / 2; i; --i)
        sift(i - 1, count);
    for (size_t i = count; i > 1; --i) {
        auto old = values[0];
        values[0] = values[i - 1];
        values[i - 1] = old;
        sift(0, i - 1);
    }
}

void distribution(const char* name, uint64_t* values, size_t count, unsigned round) {
    sort(values, count);
    Line out;
    out.text("task-scale metric=");
    out.text(name);
    out.field("population", population);
    out.field("round", round);
    out.field("samples", count);
    out.field("p50_ns", values[count / 2]);
    out.field("p99_ns", values[(count - 1) * 99 / 100]);
    out.field("max_ns", values[count - 1]);
    out.finish();
}

tunix_task_usage usage(const char* phase, unsigned round) {
    tunix_task_usage value;
    check(!tunix_get_task_usage(&value));
    Line out;
    out.text("task-scale phase=");
    out.text(phase);
    out.field("population", population);
    out.field("round", round);
    out.field("tasks", value.process_tasks);
    out.field("task_bytes", value.process_bytes);
    out.field("global_bytes", value.charged_bytes);
    out.field("cached_frame_pages", value.cached_frame_pages);
    out.field("shadow_split_pages", value.shadow_split_pages);
    out.field("metadata_bytes", value.metadata_bytes);
    out.field("user_shadow_bytes", value.user_shadow_bytes);
    out.field("va_pages", value.managed_reserved_pages);
    out.field("backing_pages", value.managed_backing_pages);
    out.field("extent_pages", value.managed_metadata_pages);
    out.field("free_pages", value.physical_free_pages);
    out.field("queued", value.cleanup_queued);
    out.field("held", value.cleanup_waiting);
    out.field("queue_acquisitions", value.queue_acquisitions);
    out.field("queue_wait_ns", value.queue_wait_ns);
    out.field("queue_hold_ns", value.queue_hold_ns);
    out.field("queue_hold_max_ns", value.queue_hold_max_ns);
    uint64_t samples = 0, cumulative = 0, p99 = 0;
    for (auto count : value.queue_hold_histogram)
        samples += count;
    for (unsigned bucket = 0; bucket < 32; ++bucket) {
        cumulative += value.queue_hold_histogram[bucket];
        if (samples && cumulative >= (samples * 99 + 99) / 100) {
            p99 = bucket == 31 ? UINT64_MAX : (1ull << (bucket + 1)) - 1;
            break;
        }
    }
    out.field("queue_hold_p99_upper_ns", p99);
    out.field("timer_irqs", value.timer_interrupts);
    out.field("timer_handler_max_ns", value.timer_handler_max_ns);
    out.field("remote_ipis", value.remote_ipis);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    tunix_runtime_stats runtime;
    tunix_thread_runtime_stats(&runtime);
    out.field("runtime_mapped_bytes", runtime.mapped_bytes);
#endif
    out.finish();
    return value;
}

uint64_t timer_deadline;
uint32_t timer_armed;

void* timed_worker(void*) {
    __atomic_add_fetch(&ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&gate, __ATOMIC_ACQUIRE))
        futex(&gate, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    const auto begin = now();
    check(begin < timer_deadline);
    __atomic_add_fetch(&timer_armed, 1u, __ATOMIC_RELEASE);
    delay(timer_deadline - begin);
    return nullptr;
}

void timers() {
    const auto count = population < 4096 ? population : 4096;
    ready = gate = timer_armed = 0;
    pthread_attr_t attr;
    check(!pthread_attr_init(&attr) && !pthread_attr_setstacksize(&attr, 65536));
    for (unsigned i = 0; i < count; ++i)
        check(!pthread_create(&samples[i].handle, &attr, timed_worker, nullptr));
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != count)
        sched_yield();
    timer_deadline = now() + 2000000000;
    __atomic_store_n(&gate, 1u, __ATOMIC_RELEASE);
    while (futex(&gate, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 64, nullptr) > 0)
        sched_yield();
    while (__atomic_load_n(&timer_armed, __ATOMIC_ACQUIRE) != count)
        sched_yield();
    check(now() < timer_deadline);
    usage("timers-armed", count);
    for (unsigned i = 0; i < count; ++i)
        check(!pthread_join(samples[i].handle, nullptr));
    usage("timers-drained", count);
    check(!pthread_attr_destroy(&attr));
}

void processes(uint64_t* times) {
    const auto count = population < 256 ? population : 256;
    int command[2], ready_pipe[2];
    check(!pipe(command) && !pipe(ready_pipe));
    pid_t children[256];
    const auto begin = now();
    for (unsigned i = 0; i < count; ++i) {
        const auto started = now();
        children[i] = fork();
        check(children[i] >= 0);
        if (!children[i]) {
            char byte = 'x';
            check(write(ready_pipe[1], &byte, 1) == 1 && read(command[0], &byte, 1) == 1);
            _exit(0);
        }
        times[i] = now() - started;
    }
    for (unsigned i = 0; i < count; ++i) {
        char byte;
        check(read(ready_pipe[0], &byte, 1) == 1);
    }
    usage("processes-parked", count);
    const auto created = now();
    distribution("fork", times, count, 0);
    char bytes[256]{};
    check(write(command[1], bytes, count) == count);
    for (unsigned i = 0; i < count; ++i) {
        int status;
        const auto started = now();
        check(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) &&
              !WEXITSTATUS(status));
        times[i] = now() - started;
    }
    Line out;
    out.text("task-scale phase=process-timing");
    out.field("population", count);
    out.field("create_batch_ns", created - begin);
    out.field("wake_wait_ns", now() - created);
    out.finish();
    distribution("waitpid", times, count, 0);
    check(!close(command[0]) && !close(command[1]) && !close(ready_pipe[0]) &&
          !close(ready_pipe[1]));
    usage("processes-drained", count);
}

}

extern "C" void task_scale() {
    static_assert(population <= 65536);
    samples = static_cast<Sample*>(allocate(sizeof(Sample) * population));
    auto* times = static_cast<uint64_t*>(allocate(sizeof(uint64_t) * population));
    pthread_t warm;
    check(!pthread_create(&warm, nullptr, empty, nullptr) && !pthread_join(warm, nullptr));
    // Permit the host runner to rehome late-created QEMU helper threads before
    // timing starts. This is a measurement checkpoint, not a runtime dependency.
    Line checkpoint;
    checkpoint.text("task-scale checkpoint");
    checkpoint.finish();
    delay(1000000000);
    Line start;
    start.text("task-scale measurement-start");
    start.finish();
    const auto baseline = usage("baseline", 0);
    delay(100000000);
    usage("idle-sample", 0);
    pthread_attr_t attr;
    check(!pthread_attr_init(&attr) && !pthread_attr_setstacksize(&attr, 65536));
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    uint64_t drained_mappings = 0;
#endif
    for (unsigned round = 0; round < TUNIX_TASK_SCALE_ROUNDS; ++round) {
        ready = gate = completed = 0;
        check(!pthread_attr_setdetachstate(&attr, round & 1 ? PTHREAD_CREATE_DETACHED
                                                            : PTHREAD_CREATE_JOINABLE));
        const auto creation = now();
        for (unsigned i = 0; i < population; ++i) {
            const auto begin = now();
            const auto error = pthread_create(&samples[i].handle, &attr, worker,
                                              reinterpret_cast<void*>(uintptr_t(i)));
            if (error) {
                Line out;
                out.text("task-scale admission-failed");
                out.field("created", i);
                out.field("error", error);
                out.finish();
            }
            check(!error);
            samples[i].create = now() - begin;
            if ((i & 1023) == 1023) {
                Line out;
                out.text("task-scale progress");
                out.field("created", i + 1);
                out.field("round", round);
                out.finish();
            }
        }
        const auto created = now();
        while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != population)
            sched_yield();
        delay(10000000);
        const auto parked = usage("parked", round);
        check(parked.process_tasks == baseline.process_tasks + population);
        for (unsigned i = 0; i < population; ++i)
            times[i] = samples[i].create;
        distribution("create", times, population, round);
        const auto probes = population < 4096 ? population : 4096;
        for (unsigned i = 0; i < probes; ++i) {
            const auto begin = now();
            check(!tgkill(getpid(), samples[(uint64_t(i) * 7919) % population].tid, 0));
            times[i] = now() - begin;
        }
        distribution("lookup", times, probes, round);
        if (!round && population <= 1024) {
            const auto self = pthread_self();
            const auto child = fork();
            check(child >= 0);
            if (!child) {
                check(pthread_self() == self &&
                      pthread_join(samples[population - 1].handle, nullptr) == ESRCH);
                pthread_t fresh;
                check(!pthread_create(&fresh, nullptr, empty, nullptr) &&
                      !pthread_join(fresh, nullptr));
                _exit(0);
            }
            int status;
            check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        }
        released = now();
        __atomic_store_n(&gate, 1u, __ATOMIC_RELEASE);
        // Bound each futex wake's queue-lock work; all awakened tasks compete
        // through four yields before retirement, exercising a runnable burst.
        while (futex(&gate, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 64, nullptr) > 0)
            sched_yield();
        if (!(round & 1)) {
            for (unsigned i = 0; i < population; ++i) {
                const auto begin = now();
                void* result;
                check(!pthread_join(samples[i].handle, &result) && uintptr_t(result) == i + 1);
                samples[i].join = now() - begin;
            }
        }
        tunix_task_usage drained;
        do {
            check(!tunix_get_task_usage(&drained));
            if (drained.process_tasks == baseline.process_tasks)
                break;
            check(now() - released < 300000000000ull);
            delay(1000000);
        } while (true);
        check(__atomic_load_n(&completed, __ATOMIC_ACQUIRE) == population);
        check(drained.process_bytes == baseline.process_bytes);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
        tunix_runtime_stats runtime;
        do {
            tunix_thread_runtime_stats(&runtime);
            if (!(round & 1) || runtime.mapped_bytes == drained_mappings)
                break;
            check(now() - released < 300000000000ull);
            delay(1000000);
        } while (true);
        drained_mappings = runtime.mapped_bytes;
#endif
        const auto elapsed = now();
        usage("drained", round);
        Line out;
        out.text("task-scale phase=timing");
        out.field("population", population);
        out.field("round", round);
        out.field("create_batch_ns", created - creation);
        out.field("wake_run_reclaim_ns", elapsed - released);
        out.finish();
        for (unsigned i = 0; i < population; ++i)
            times[i] = samples[i].wake;
        distribution("wake", times, population, round);
        if (!(round & 1)) {
            for (unsigned i = 0; i < population; ++i)
                times[i] = samples[i].join;
            distribution("join", times, population, round);
        }
    }
    check(!pthread_attr_destroy(&attr));
    timers();
    processes(times);
    check(!munmap(times, sizeof(uint64_t) * population));
    check(!munmap(samples, sizeof(Sample) * population));
    Line done;
    done.text("task-scale complete");
    done.field("population", population);
    done.finish();
    for (;;)
        delay(1000000000);
}
#endif
