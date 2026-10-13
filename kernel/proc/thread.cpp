#include <kernel/thread.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/clock.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>
#include <kernel/smp.hpp>
#include <new> // Placement construction only; no global allocating new/delete.
extern "C" void x86_switch_context(uintptr_t* old_stack, uintptr_t new_stack);
namespace kernel::thread {
enum class State : uint8_t { free, ready, running, sleeping, dead, retired };
struct Thread {
    Thread() : sleeper(wake, this) {}
    uintptr_t stack = 0;
    memory::PageAllocation allocation;
    Function function = nullptr;
    void* context = nullptr;
    Thread* next = nullptr;
    x86::CpuId cpu{};
    State state = State::free;
    static void wake(void* pointer);
    timer::Timer sleeper;
};
namespace {
alignas(Thread) uint8_t storage[64][sizeof(Thread)];
Thread* threads[64];
struct Scheduler { uintptr_t idle_stack = 0, idle_top = 0; Thread* current = nullptr; Thread* head = nullptr; Thread* tail = nullptr; };
Scheduler schedulers[x86::max_cpus];
Scheduler& scheduler() { return schedulers[x86::current_cpu().id.value]; }
void enqueue(Scheduler& s, Thread& t) {
    t.next = nullptr;
    if (s.tail) s.tail->next = &t; else s.head = &t;
    s.tail = &t; t.state = State::ready;
}
[[noreturn]] void enter() {
    x86::enable_interrupts();
    auto* t = scheduler().current;
    t->function(t->context);
    x86::disable_interrupts();
    t->state = State::dead;
    x86_switch_context(&t->stack, scheduler().idle_stack);
    debug::panic("thread", "returned to exited thread");
}
}
void Thread::wake(void* pointer) {
    auto& t = *static_cast<Thread*>(pointer);
    x86::IrqGuard guard;
    if (t.state == State::sleeping) enqueue(scheduler(), t);
}
void initialize_local() { scheduler().idle_top = x86::current_cpu().tss.rsp[0]; }
Thread* create(Function function, void* context, x86::CpuId cpu) {
    x86::IrqGuard guard;
    if (x86::current_cpu().id.value || !function || cpu.value >= x86::max_cpus ||
        x86::current_cpu().interrupt_depth) return nullptr;
    if (cpu.value && x86::cpu_at(cpu).id.value != cpu.value) return nullptr;
    for (size_t i = 0; i < 64; ++i) {
        if (threads[i] && threads[i]->state != State::free) continue;
        auto& t = *new (storage[i]) Thread;
        threads[i] = &t;
        t.allocation = memory::allocate_pages(4, true);
        if (!t.allocation.base) return nullptr;
        t.function = function; t.context = context; t.cpu = cpu;
        auto* stack = reinterpret_cast<uintptr_t*>(static_cast<uint8_t*>(t.allocation.base) + 4 * 4096);
        *--stack = 0; // SysV function-entry stack alignment (RSP mod 16 == 8).
        *--stack = reinterpret_cast<uintptr_t>(enter);
        for (unsigned i = 0; i < 6; ++i) *--stack = 0;
        t.stack = reinterpret_cast<uintptr_t>(stack);
        if (cpu.value && __atomic_load_n(&x86::cpu_at(cpu).online, __ATOMIC_ACQUIRE)) {
            if (!smp::call(cpu, [](void* p) { enqueue(scheduler(), *static_cast<Thread*>(p)); }, &t)) {
                memory::free_pages(t.allocation); return nullptr;
            }
        } else enqueue(schedulers[cpu.value], t);
        return &t;
    }
    return nullptr;
}
void yield() {
    const auto state = x86::irq_save();
    auto& s = scheduler(); auto* t = s.current;
    if (!t || x86::current_cpu().interrupt_depth || x86::current_cpu().draining_work)
        debug::panic("thread", "yield outside thread context");
    enqueue(s, *t);
    x86_switch_context(&t->stack, s.idle_stack);
    x86::irq_restore(state);
}
bool sleep_until(uint64_t deadline) {
    const auto state = x86::irq_save();
    auto& s = scheduler(); auto* t = s.current;
    if (!t || x86::current_cpu().interrupt_depth || x86::current_cpu().draining_work || !timer::arm(t->sleeper, deadline)) {
        x86::irq_restore(state); return false;
    }
    t->state = State::sleeping;
    x86_switch_context(&t->stack, s.idle_stack);
    x86::irq_restore(state); return true;
}
bool run_one() {
    x86::IrqGuard guard;
    auto& s = scheduler();
    if (s.current || !s.head || x86::current_cpu().draining_work) return false;
    auto* t = s.head; s.head = t->next;
    if (!s.head) s.tail = nullptr;
    t->next = nullptr; t->state = State::running; s.current = t;
    x86::set_kernel_entry_stack(reinterpret_cast<uintptr_t>(t->allocation.base) + t->allocation.count * 4096);
    x86_switch_context(&s.idle_stack, t->stack);
    s.current = nullptr;
    x86::set_kernel_entry_stack(s.idle_top);
    if (t->state == State::dead) __atomic_store_n(&t->state, State::retired, __ATOMIC_RELEASE);
    return true;
}
bool finished(const Thread& thread) { return __atomic_load_n(&thread.state, __ATOMIC_ACQUIRE) == State::retired; }
bool reap(Thread& t) {
    x86::IrqGuard guard;
    if (x86::current_cpu().id.value || !finished(t) || t.sleeper.queued || t.sleeper.running || t.sleeper.index != SIZE_MAX) return false;
    if (!memory::free_pages(t.allocation)) return false;
    t.allocation = {}; t.sleeper.owner = UINT32_MAX; t.state = State::free; return true;
}
[[noreturn]] void idle() {
    x86::enable_interrupts();
    for (;;) {
        irq::drain_deferred(32);
        if (run_one()) continue;
        x86::disable_interrupts();
        if (scheduler().head || x86::current_cpu().deferred.pending()) { x86::enable_interrupts(); continue; }
        asm volatile("sti; hlt" : : : "memory"); // No lost wakeup between checking and sleeping.
    }
}
bool self_test() {
    struct Probe { unsigned steps = 0; bool ok = true; } probe;
    auto fn = [](void* p) {
        auto& data = *static_cast<Probe*>(p);
        for (unsigned i = 0; i < 8; ++i) { ++data.steps; yield(); }
        const auto deadline = clock::now() + 2000000;
        const auto slept = sleep_until(deadline); const auto woke = clock::now();
        data.ok &= slept && woke >= deadline;
    };
    auto* a = create(fn, &probe); auto* b = create(fn, &probe);
    if (!a || !b) { KLOG(error, "thread", "test allocation failed"); return false; }
    x86::enable_interrupts();
    const auto limit = clock::now() + 200000000;
    while ((!finished(*a) || !finished(*b)) && clock::now() < limit) {
        irq::drain_deferred(32);
        if (!run_one()) {
            x86::disable_interrupts();
            if (!scheduler().head && !x86::current_cpu().deferred.pending()) asm volatile("sti; hlt" : : : "memory");
            else x86::enable_interrupts();
        }
    }
    x86::disable_interrupts();
    KLOG(debug, "thread", "self-test steps=%u success=%u", uint64_t(probe.steps), uint64_t(probe.ok));
    return probe.ok && probe.steps == 16 && finished(*a) && finished(*b) && reap(*a) && reap(*b);
}
}
