// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_bitmap.hpp>
#include "../proc/internal.hpp"
#include <kernel/preempt.hpp>
#include <kernel/wait.hpp>
#include <kernel/heap.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/cpu_policy.hpp>
#if TUNIX_SELF_TESTS
namespace kernel::thread {
namespace {
void verify(bool ok, unsigned line) {
    if (!ok) {
        KLOG(error, "scheduler-test", "failed line=%u", uint64_t(line));
        debug::panic("scheduler-test", "assertion failed");
    }
}

#define check(...) verify(bool(__VA_ARGS__), __LINE__)

struct Test {
    Completion start;
    Mutex mutex;
    unsigned counter = 0;
    unsigned done = 0;
};

void stress(void* pointer) {
    auto& test = *static_cast<Test*>(pointer);
    check(test.start.wait(clock::now() + 2000000000) == WaitResult::ready);
    for (unsigned n = 0; n < 12; ++n) {
        check(test.mutex.lock());
        const auto old = test.counter;
        yield(); // Deliberately hold a sleeping mutex across scheduling.
        test.counter = old + 1;
        test.mutex.unlock();
        // Exercise both IF-on and IF-off memory callers on every CPU. Other
        // CPUs can be in the same locks while a shootdown is in progress.
        const auto flags = x86::irq_save();
        if (n & 1)
            x86::enable_interrupts();
        auto pages = memory::allocate_pages(2, true);
        auto* small = static_cast<uint64_t*>(memory::allocate(96));
        auto* large = static_cast<uint64_t*>(memory::allocate(5000));
        check(pages.base && small && large);
        *small = 0x1234 + n;
        *large = 0x9876 + n;
        auto* word = static_cast<uint64_t*>(pages.base);
        *word = 0xabcdef + n;
        memory::Mapping mapping;
        check(memory::query({reinterpret_cast<uintptr_t>(word)}, mapping));
        check(*small == 0x1234 + n && *large == 0x9876 + n && *word == 0xabcdef + n);
        check(memory::deallocate(small) && memory::deallocate(large) && memory::free_pages(pages));
        if (n < 2) {
            const auto frame = memory::pages.allocate();
            const memory::VirtualAddress va{memory::mapping_base + 0x1000000 +
                                            x86::current_cpu().id.value * 4096};
            check(frame && memory::map_page(va, {frame}, memory::Access::read_write));
            *reinterpret_cast<volatile uint64_t*>(va.value) = 0x7788;
            check(memory::protect_page(va, memory::Access::read_only));
            check(memory::query(va, mapping) && mapping.access == memory::Access::read_only);
            check(*reinterpret_cast<volatile uint64_t*>(va.value) == 0x7788);
            check(memory::unmap_page(va) && memory::pages.release(frame));
        }
        x86::irq_restore(flags);
        check(sleep_until(clock::now() + 100000));
    }
    auto* process = process::create_kernel("concurrent-process");
    check(process != nullptr);
    auto* child = create(*process, [](void*) { yield(); }, nullptr);
    check(child && join(*child, clock::now() + 2000000000) == WaitResult::ready);
    check(process::usage_sampling_self_test(*process));
    account::Usage sampled;
    check(usage_times(*child, sampled, true));
    check(usage_times(*current(), sampled, true));
    check(reap(*child) && process::destroy(*process));
    __atomic_add_fetch(&test.done, 1u, __ATOMIC_RELEASE);
}

// Explicit gates prove overlapping readers and writer preference without
// relying on timing or on multiple physical CPUs being available.
struct RwProbe {
    RwLock lock;
    Completion entered;
    Completion release;
    unsigned order = 0;
    unsigned value = 0;
};

void await_sleep(Thread& task) {
    const auto limit = clock::now() + 2000000000;
    for (;;) {
        {
            LockedIrq guard(task.lock);
            if (__atomic_load_n(&task.state, __ATOMIC_ACQUIRE) == State::sleeping)
                return;
        }
        check(clock::now() < limit);
        yield();
    }
}

void mutex_tests(unsigned cpus) {
    struct Probe {
        Mutex lock;
        unsigned count = 0;
    } probe;

    check(probe.lock.try_lock() && !probe.lock.try_lock());
    auto* timed = create(
        [](void* p) {
            auto& probe = *static_cast<Probe*>(p);
            check(!probe.lock.try_lock());
            check(!probe.lock.lock(clock::now() + 1000000));
        },
        &probe, {cpus - 1});
    check(timed && join(*timed, clock::now() + 2000000000) == WaitResult::ready && reap(*timed));
    probe.lock.unlock(); // The only waiter timed out before release.
    check(probe.lock.try_lock());

    // Multiple registrations must survive a fast-path contender racing
    // the first wake. Include the one-CPU case to force owner preemption.
    Thread* tasks[4];
    for (auto& task : tasks) {
        task = create(
            [](void* p) {
                auto& probe = *static_cast<Probe*>(p);
                for (unsigned n = 0; n < 128; ++n) {
                    check(probe.lock.lock(clock::now() + 2000000000));
                    auto before = probe.count;
                    if (!(n % 16))
                        yield();
                    check(probe.count == before);
                    ++probe.count;
                    probe.lock.unlock();
                }
            },
            &probe, {unsigned((&task - tasks) % cpus)});
        check(task);
        await_sleep(*task);
    }
    probe.lock.unlock();
    for (unsigned n = 0; n < 128; ++n) {
        if (probe.lock.try_lock())
            probe.lock.unlock();
        yield();
    }
    for (auto* task : tasks)
        check(join(*task, clock::now() + 2000000000) == WaitResult::ready && reap(*task));
    check(probe.count == 4 * 128 && probe.lock.try_lock());
    probe.lock.unlock();
}

void rw_tests(unsigned cpus, const x86::CpuBitmap& online) {
    x86::CpuBitmap destination;
    check(destination.configure(cpus));
    RwProbe probe;
    unsigned token;
    check(probe.lock.try_lock());
    check(!probe.lock.try_lock_shared(token));
    probe.lock.unlock();
    check(probe.lock.try_lock_shared(token));
    probe.lock.unlock_shared(token);
    check(probe.lock.lock_shared(token) && !probe.lock.try_lock());
    auto* reader = create(
        [](void* p) {
            auto& probe = *static_cast<RwProbe*>(p);
            unsigned token;
            check(probe.lock.lock_shared(token));
            probe.entered.signal();
            check(probe.release.wait() == WaitResult::ready);
            probe.lock.unlock_shared(token);
        },
        &probe, {cpus - 1});
    check(reader && probe.entered.wait(clock::now() + 2000000000) == WaitResult::ready);
    auto* writer = create(
        [](void* p) {
            auto& probe = *static_cast<RwProbe*>(p);
            check(probe.lock.lock());
            check(probe.order == 0);
            probe.order = 1;
            probe.value = 42;
            yield(); // Sleeping ownership can survive migration/preemption.
            probe.lock.unlock();
        },
        &probe, {cpus - 1});
    check(writer);
    check(!probe.lock.try_lock());
    await_sleep(*writer); // Writer registration must precede the late reader.
    unsigned speculative_token;
    check(!probe.lock.try_lock_shared(speculative_token));
    auto* late = create(
        [](void* p) {
            auto& probe = *static_cast<RwProbe*>(p);
            unsigned token;
            check(probe.lock.lock_shared(token));
            check(probe.order == 1 && probe.value == 42);
            probe.lock.unlock_shared(token);
        },
        &probe, {0});
    check(late);
    await_sleep(*late);
    if (cpus > 1) {
        const auto origin = x86::current_cpu().id.value;
        destination.set((origin + 1) % cpus);
        check(set_affinity(*current(), destination));
        yield();
        check(x86::current_cpu().id.value != origin);
    }
    probe.lock.unlock_shared(token);
    check(set_affinity(*current(), online));
    // The first reader still owns a lease; releasing it must wake the writer.
    probe.release.signal();
    Thread* tasks[] = {reader, writer, late};
    for (auto* task : tasks) {
        check(join(*task, clock::now() + 2000000000) == WaitResult::ready);
        check(reap(*task));
    }
    // Exercise the production VM read paths while another reader owns a lease.
    // An accidental exclusive acquisition in either path would deadlock here.
    auto* space = user::create_space();
    constexpr uintptr_t address = 0x100000;
    check(space && user::map(*space, address, 8192, user::read | user::write));
    const uint64_t expected = 0x123456789abcdef0;
    check(user::copy_to(*space, address, &expected, sizeof(expected)));
    check(user::protect(*space, address, 4096, user::read | user::execute));
    check(space->topology.lock_shared(token));
    auto* copier = create(
        [](void* p) {
            auto& space = *static_cast<user::Space*>(p);
            uint64_t value = 0;
            check(user::copy_from(space, &value, address, sizeof(value)));
            check(value == expected && user::executable(space, address));
        },
        space, {cpus - 1});
    check(copier && join(*copier, clock::now() + 2000000000) == WaitResult::ready);
    check(reap(*copier));
    auto& domain = space->domains[(address >> 12) % user::Space::domain_count].mutex;
    check(domain.lock());
    auto* writer_other_page = create(
        [](void* p) {
            const uint64_t value = 42;
            check(user::copy_to(*static_cast<user::Space*>(p), address + 4096, &value,
                                sizeof(value)));
        },
        space, {cpus - 1});
    check(writer_other_page &&
          join(*writer_other_page, clock::now() + 2000000000) == WaitResult::ready);
    check(reap(*writer_other_page));
    domain.unlock();
    space->topology.unlock_shared(token);
    user::release_space(*space);
    KLOG(info, "scheduler", "RW lock concurrent readers/writer admission/wakeups passed");
}

struct CallbackProbe {
    Completion fired;
    bool resumed = false;
};

void slow_callback(void* pointer) {
    auto& probe = *static_cast<CallbackProbe*>(pointer);
    check(is_worker() && in_deferred() && !preempt::can_block());
    probe.fired.signal(); // The waking thread may preempt this worker here.
    const auto limit = clock::now() + 1000000000;
    while (!__atomic_load_n(&probe.resumed, __ATOMIC_ACQUIRE) && clock::now() < limit)
        x86::pause();
    check(__atomic_load_n(&probe.resumed, __ATOMIC_ACQUIRE));
    check(is_worker() && in_deferred() && !preempt::can_block());
}

struct WaitProbe {
    Completion event;
    WaitResult result = WaitResult::invalid;
    uint64_t deadline = 0;
};

void wait_migrate(void* pointer) {
    auto& probe = *static_cast<WaitProbe*>(pointer);
    const auto deadline = clock::now() + 30000000;
    __atomic_store_n(&probe.deadline, deadline, __ATOMIC_RELEASE);
    probe.result = probe.event.wait(deadline);
    yield();
}

// Exercise wake-before-park, expiry/cancel races, and affinity changes while
// timer ownership is pinned. Each stack must become runnable exactly once.
void wait_tests(unsigned cpus) {
    CallbackProbe callback;
    timer::Timer timer(slow_callback, &callback);
    check(timer::arm(timer, clock::now() + 100000));
    check(callback.fired.wait(clock::now() + 2000000000) == WaitResult::ready);
    check(!in_deferred() && preempt::can_block());
    __atomic_store_n(&callback.resumed, true, __ATOMIC_RELEASE);
    while (!timer::cancel(timer))
        yield(); // Callback claimed but not complete.
    for (unsigned n = 0; n < 12; ++n) {
        WaitProbe probe;
        Thread* task;
        for (unsigned attempt = 0;; ++attempt) {
            check(attempt < 8);
            task = create(wait_migrate, &probe, {cpus - 1});
            check(task);
            // A descheduled observer can miss the entire timed wait. Retry
            // that inconclusive attempt, never count it as migration coverage.
            const auto limit = clock::now() + 1000000000;
            bool blocked = false;
            for (;;) {
                {
                    LockedIrq guard(task->lock);
                    blocked = __atomic_load_n(&task->state, __ATOMIC_ACQUIRE) == State::sleeping;
                }
                if (blocked || finished(*task))
                    break;
                check(clock::now() < limit);
                yield();
            }
            if (blocked)
                break;
            check(probe.result == WaitResult::timed_out && reap(*task));
        }
        const auto target = 0u;
        check(set_affinity(*task, 1ull << target));
        if (n % 3 == 1)
            probe.event.signal();
        if (n % 3 == 2) {
            check(sleep_until(__atomic_load_n(&probe.deadline, __ATOMIC_ACQUIRE)));
            probe.event.signal(); // Race the remote timeout delivery.
        }
        check(join(*task, clock::now() + 2000000000) == WaitResult::ready);
        if (n % 3 != 2)
            check(probe.result == (n % 3 == 1 ? WaitResult::ready : WaitResult::timed_out));
        else
            check(probe.result == WaitResult::ready || probe.result == WaitResult::timed_out);
        check(assigned_cpu(*task).value == target && reap(*task));
    }
}

// Keep the local consumer excluded so another CPU must steal the queued
// thread. Explicit affinity then broadening distinguishes placement from stealing.
void steal_test(unsigned cpus, const x86::CpuBitmap& online) {
    if (cpus < 2)
        return;
    unsigned observed = 0;
    x86::IrqGuard guard; // Keep CPU 0 from consuming its own queued thread.
    check(x86::current_cpu().id.value == 0);
    auto* task = create(
        [](void* pointer) {
            __atomic_store_n(static_cast<unsigned*>(pointer), x86::current_cpu().id.value + 1,
                             __ATOMIC_RELEASE);
        },
        &observed, {0});
    check(task && set_affinity(*task, online));
    const auto limit = clock::now() + 1000000000;
    // The source CPU is intentionally prevented from processing its balance
    // deadline. Idle HLT peers inspect only bounded rotating candidates, so a
    // single wake need not visit this source when LLC topology is unknown.
    // Supply one wake round per CPU instead of relying on incidental VM wakes.
    for (unsigned round = 0; round < cpus && !finished(*task); ++round) {
        for (unsigned cpu = 1; cpu < cpus; ++cpu)
            check(smp::call({cpu}, [](void*) {}, nullptr));
        const auto next = clock::now() + 1000000;
        while (!finished(*task) && clock::now() < next)
            x86::pause();
    }
    while (!finished(*task) && clock::now() < limit)
        x86::pause();
    const bool retired = finished(*task);
    const bool remote = observed > 1;
    const bool reclaimed = retired && reap(*task);
    if (!retired || !remote || !reclaimed)
        KLOG(error, "scheduler-test", "steal retired=%u observed=%u reclaimed=%u",
             uint64_t(retired), uint64_t(observed), uint64_t(reclaimed));
    check(retired && remote && reclaimed);
}

#if (TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST) || TUNIX_SCHED_SHARED
void busy_assistance_test(unsigned cpus, bool restricted) {
    if (cpus < 2)
        return;

    struct Load {
        unsigned entered = 0;
        bool stop = false, escaped = false;
    } load;

    OwnedArray<Thread*> pinned;
    x86::CpuBitmap mask;
    check(pinned.allocate(cpus) && mask.configure(cpus));
    for (unsigned cpu = 0; cpu < cpus; ++cpu)
        if (!restricted || !cpu || cpu == cpus - 1)
            mask.set(cpu);
    Thread* mobile[4]{};
    for (unsigned cpu = 1; cpu < cpus; ++cpu) {
        pinned[cpu] = create(
            [](void* pointer) {
                auto& data = *static_cast<Load*>(pointer);
                __atomic_add_fetch(&data.entered, 1u, __ATOMIC_RELEASE);
                while (!__atomic_load_n(&data.stop, __ATOMIC_ACQUIRE))
                    x86::pause();
            },
            &load, {cpu});
        check(pinned[cpu]);
    }
    const auto all = cpus - 1;
    const auto started = clock::now() + 1000000000;
    while (__atomic_load_n(&load.entered, __ATOMIC_ACQUIRE) != all && clock::now() < started)
        x86::pause();
    check(__atomic_load_n(&load.entered, __ATOMIC_ACQUIRE) == all);
    {
        x86::IrqGuard guard;
        // Every destination now has a sole CPU-bound pinned runner. Widen
        // affinity only after publication on CPU 0, bypassing initial placement.
        for (auto& task : mobile) {
            task = create(
                [](void* pointer) {
                    auto& data = *static_cast<Load*>(pointer);
                    while (!__atomic_load_n(&data.stop, __ATOMIC_ACQUIRE)) {
                        {
                            x86::IrqGuard guard;
                            if (x86::current_cpu().id.value != 0)
                                __atomic_store_n(&data.escaped, true, __ATOMIC_RELEASE);
                        }
                        x86::pause();
                    }
                },
                &load, {0});
            check(task && set_affinity(*task, mask));
        }
    }
    const auto deadline = clock::now() + 1000000000;
    while (!__atomic_load_n(&load.escaped, __ATOMIC_ACQUIRE) && clock::now() < deadline)
        x86::pause();
    const bool escaped = __atomic_load_n(&load.escaped, __ATOMIC_ACQUIRE);
    __atomic_store_n(&load.stop, true, __ATOMIC_RELEASE);
    for (auto* task : mobile)
        check(join(*task, clock::now() + 1000000000) == WaitResult::ready && reap(*task));
    for (unsigned cpu = 1; cpu < cpus; ++cpu)
        check(join(*pinned[cpu], clock::now() + 1000000000) == WaitResult::ready &&
              reap(*pinned[cpu]));
    check(escaped);
    KLOG(info, "scheduler", "bounded busy-queue assistance passed CPUs=%u restricted=%u",
         uint64_t(cpus), uint64_t(restricted));
}
#endif

void timer_population_test() {
    if (task_resource::limits().threads < 256)
        return; // H2 keeps its separate bounded population contract.

    struct Probe {
        Completion start;
        uint64_t deadline = 0;
        unsigned entered = 0;
    } probe;

    Thread* tasks[160]{};
    for (auto& task : tasks) {
        task = create(
            [](void* arg) {
                auto& p = *static_cast<Probe*>(arg);
                check(p.start.wait() == WaitResult::ready);
                __atomic_add_fetch(&p.entered, 1u, __ATOMIC_RELEASE);
                check(sleep_until(p.deadline));
            },
            &probe, {0});
        check(task);
    }
    probe.deadline = clock::now() + 1000000000;
    probe.start.signal();
    while (__atomic_load_n(&probe.entered, __ATOMIC_ACQUIRE) != 160) {
        check(clock::now() < probe.deadline);
        yield();
    }
    for (auto* task : tasks)
        await_sleep(*task);
    {
        const auto flags = x86::irq_save();
        check(x86::current_cpu().timers.size() >= 160);
        x86::irq_restore(flags);
    }
    for (auto* task : tasks)
        check(join(*task, clock::now() + 2000000000) == WaitResult::ready && reap(*task));
    KLOG(info, "scheduler", "160 simultaneous CPU-local timed sleepers passed");
}

void bsp_control_test(unsigned cpus) {
    struct Probe {
        Completion entered, release;
        CpuMask requested;
    } probe{{}, {}, 1ull << (cpus > 1 ? 1u : 0u)};

    auto* task = create(
        [](void* pointer) {
            auto& probe = *static_cast<Probe*>(pointer);
            {
                BspControlScope outer;
                {
                    BspControlScope inner;
                    probe.entered.signal();
                    check(probe.release.wait(clock::now() + 2000000000) == WaitResult::ready);
                    check(!x86::current_cpu().id.value && affinity(*current()) == 1);
                }
                check(affinity(*current()) == 1);
                check(requested_affinity(*current()) == probe.requested);
            }
            for (unsigned n = 0;
                 x86::current_cpu().id.value != unsigned(__builtin_ctzll(probe.requested)) &&
                 n < 1000;
                 ++n)
                yield();
            check(affinity(*current()) == probe.requested &&
                  x86::current_cpu().id.value == unsigned(__builtin_ctzll(probe.requested)));
        },
        &probe);
    check(task && probe.entered.wait(clock::now() + 2000000000) == WaitResult::ready);
    // A sibling's SET cannot move an in-flight control operation or be lost
    // when the scope restores the mask. This is the real scheduler handoff.
    check(set_affinity(*task, probe.requested));
    check(affinity(*task) == 1 && requested_affinity(*task) == probe.requested);
    probe.release.signal();
    check(join(*task, clock::now() + 2000000000) == WaitResult::ready && reap(*task));
    KLOG(info, "scheduler", "nested BSP control and concurrent affinity restoration passed");
}

void orchestrate(void*) {
    Test test;
    OwnedArray<Thread*> tasks;
    const auto cpus = smp::online_count();
    x86::CpuBitmap online, destination;
    check(tasks.allocate(cpus) && online.configure(cpus) && destination.configure(cpus));
    for (unsigned cpu = 0; cpu < cpus; ++cpu)
        online.set(cpu);
    bsp_control_test(cpus);
    for (unsigned i = 0; i < cpus; ++i) {
        tasks[i] = create(stress, &test, {i});
        check(tasks[i]);
    }
    test.start.signal();
    for (unsigned i = 0; i < cpus; ++i) {
        check(join(*tasks[i], clock::now() + 5000000000) == WaitResult::ready);
        check(reap(*tasks[i]));
    }
    check(test.counter == cpus * 12 && test.done == cpus);
    if (cpus > 1) {
        struct ClockProbe {
            unsigned running = 0, stop = 0;
        } probe;

        auto* target = create(
            [](void* pointer) {
                auto& probe = *static_cast<ClockProbe*>(pointer);
                __atomic_store_n(&probe.running, 1u, __ATOMIC_RELEASE);
                while (!__atomic_load_n(&probe.stop, __ATOMIC_ACQUIRE))
                    x86::pause();
            },
            &probe, {1});
        check(target);
        const auto deadline = clock::now() + 2000000000;
        while (!__atomic_load_n(&probe.running, __ATOMIC_ACQUIRE)) {
            check(clock::now() < deadline);
            yield();
        }
        account::Usage previous;
        for (unsigned i = 0; i < 32; ++i) {
            account::Usage sampled;
            check(usage_times(*target, sampled, true));
            check(sampled.kernel >= previous.kernel);
            previous = sampled;
            check(set_affinity(*target, online));
        }
        __atomic_store_n(&probe.stop, 1u, __ATOMIC_RELEASE);
        check(join(*target, clock::now() + 2000000000) == WaitResult::ready);
        check(reap(*target));
    }
    check(memory::scaling_self_test());
    steal_test(cpus, online);
#if (TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST) || TUNIX_SCHED_SHARED
    busy_assistance_test(cpus, false);
    busy_assistance_test(cpus, true);
#endif
    timer_population_test();
    wait_tests(cpus);
    mutex_tests(cpus);
    rw_tests(cpus, online);
    {
        preempt::Guard pin;
        check(!memory::allocate(32) && !memory::allocate_pages(1).base &&
              !memory::pages.allocate());
    }
    Completion never;
    check(never.wait(clock::now() + 1000000) == WaitResult::timed_out);
    check(test.mutex.try_lock());
    test.mutex.unlock();
    // CPU-local timeout ownership must be released before moving this stack.
    double value = 1.0;
    auto previous = clock::now();
    for (unsigned i = 0; i < cpus * 3; ++i) {
        const unsigned target = i % cpus;
        destination.set(target);
        check(set_affinity(*current(), destination));
        destination.clear(target);
        yield();
        check(x86::current_cpu().id.value == target && clock::now() >= previous);
        value = value * 2.0 + 0.5;
        check(sleep_until(clock::now() + 100000));
        previous = clock::now();
    }
    check(value > 1.0);
    check(set_affinity(*current(), online));
    KLOG(info, "scheduler", "SMP waits/mutex/join/migration/allocation self-test passed CPUs=%u",
         uint64_t(cpus));
}
}

bool multitasking_self_test() {
#if TUNIX_SCHED_EEVDF
    if (!realtime_affinity_self_test())
        return false;
#endif
    auto* test = create(orchestrate, nullptr, {0});
    if (!test)
        return false;
    x86::enable_interrupts();
    // The orchestrator creates and joins one stress worker per online CPU and
    // performs three serial migrations per CPU. Keep an overall watchdog
    // proportional to that work; each individual wait retains its own deadline.
    const auto limit = clock::now() + 15000000000ull + uint64_t(smp::online_count()) * 1000000000;
    while (!finished(*test) && clock::now() < limit) {
        if (!run_one())
            x86::pause();
    }
    x86::disable_interrupts();
    return finished(*test) && reap(*test);
}
}
#else
namespace kernel::thread {
bool multitasking_self_test() {
    return true;
}
}
#endif
