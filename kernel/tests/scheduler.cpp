#include "../proc/internal.hpp"
#include <kernel/preempt.hpp>
#include <kernel/wait.hpp>
#include <kernel/heap.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>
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
    check(reap(*child) && process::destroy(*process));
    __atomic_add_fetch(&test.done, 1u, __ATOMIC_RELEASE);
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
        auto* task = create(wait_migrate, &probe, {cpus - 1});
        check(task);
        // Observe the published park state; a wake here can race the actual
        // switch and must never publish the still-active stack to another CPU.
        const auto limit = clock::now() + 1000000000;
        for (;;) {
            bool blocked;
            {
                LockedIrq guard(task->lock);
                blocked = __atomic_load_n(&task->state, __ATOMIC_ACQUIRE) == State::sleeping;
            }
            if (blocked)
                break;
            check(clock::now() < limit);
            yield();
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
void steal_test(unsigned cpus) {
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
    check(task && set_affinity(*task, (1ull << cpus) - 1));
    const auto limit = clock::now() + 1000000000;
    while (!finished(*task) && clock::now() < limit)
        x86::pause();
    check(finished(*task) && observed > 1 && reap(*task));
}

void orchestrate(void*) {
    Test test;
    Thread* tasks[x86::max_cpus]{};
    const auto cpus = smp::online_count();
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
    check(memory::scaling_self_test());
    steal_test(cpus);
    wait_tests(cpus);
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
        check(set_affinity(*current(), 1ull << target));
        yield();
        check(x86::current_cpu().id.value == target && clock::now() >= previous);
        value = value * 2.0 + 0.5;
        check(sleep_until(clock::now() + 100000));
        previous = clock::now();
    }
    check(value > 1.0);
    check(set_affinity(*current(), (1ull << cpus) - 1));
    KLOG(info, "scheduler", "SMP waits/mutex/join/migration/allocation self-test passed CPUs=%u",
         uint64_t(cpus));
}
}

bool multitasking_self_test() {
    auto* test = create(orchestrate, nullptr, {0});
    if (!test)
        return false;
    x86::enable_interrupts();
    const auto limit = clock::now() + 15000000000ull;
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
