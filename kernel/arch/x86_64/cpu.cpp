#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>
#include <kernel/xstate.hpp>
#include <kernel/thread.hpp>

namespace kernel::x86 {
namespace {
CpuLocal cpus[max_cpus];
CpuLocal& bsp = cpus[0];
struct Cpuid { uint32_t a, b, c, d; };
Cpuid cpuid(uint32_t leaf, uint32_t subleaf = 0) {
    Cpuid r;
    asm volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d) : "a"(leaf), "c"(subleaf));
    return r;
}
void wrmsr(uint32_t index, uint64_t value) {
    asm volatile("wrmsr" : : "c"(index), "a"(uint32_t(value)), "d"(uint32_t(value >> 32)) : "memory");
}
}
CpuLocal& bootstrap_cpu() { return bsp; }
CpuLocal& cpu_at(CpuId id) { return cpus[id.value]; }
void initialize_cpu_local(CpuLocal& cpu) {
    cpu.self = &cpu;
    wrmsr(0xc0000101, reinterpret_cast<uintptr_t>(&cpu)); // IA32_GS_BASE
    wrmsr(0xc0000102, 0); // No user GS or SWAPGS path is exposed yet.
    auto& caps = cpu.capabilities;
    const auto basic = cpuid(0);
    const uint32_t vendor[] = {basic.b, basic.d, basic.c};
    for (unsigned i = 0; i < 12; ++i) caps.vendor[i] = vendor[i / 4] >> ((i % 4) * 8);
    const auto leaf1 = cpuid(1);
    caps.signature = leaf1.a;
    caps.apic = leaf1.d & (1u << 9);
    caps.x2apic = leaf1.c & (1u << 21);
    caps.tsc_deadline = leaf1.c & (1u << 24);
    cpu.apic_id = {leaf1.b >> 24};
    if (basic.a >= 0xb) {
        const auto topology = cpuid(0xb);
        if (topology.b) cpu.apic_id = {topology.d};
    }
    if (basic.a >= 6) caps.arat = cpuid(6).a & (1u << 2);
    if (basic.a >= 0x15) {
        const auto ratio = cpuid(0x15);
        caps.tsc_denominator = ratio.a;
        caps.tsc_numerator = ratio.b;
        caps.crystal_hz = ratio.c;
    }
    const auto extended = cpuid(0x80000000).a;
    if (extended >= 0x80000001) caps.rdtscp = cpuid(0x80000001).d & (1u << 27);
    if (extended >= 0x80000007) caps.invariant_tsc = cpuid(0x80000007).d & (1u << 8);
    if (extended >= 0x8000001e && (cpuid(0x80000001).c & (1u << 22)))
        cpu.apic_id = {cpuid(0x8000001e).a};
    xstate::initialize_local();
}
}

namespace kernel::irq {
Submit defer(DeferredWork& work) {
    x86::IrqGuard guard;
    const auto result = x86::current_cpu().deferred.enqueue(work);
    if (result == Submit::queued) thread::wake_worker();
    return result;
}
size_t drain_deferred(size_t budget) {
    if (thread::worker_started() && !thread::is_worker()) return 0;
    const bool bootstrap = !thread::is_worker();
    if (bootstrap) preempt::disable();
    auto& cpu = x86::current_cpu();
    {
        x86::IrqGuard guard;
        if (cpu.interrupt_depth || cpu.draining_work) { if (bootstrap) preempt::enable(); return 0; }
        thread::set_deferred(true);
    }
    size_t done = 0;
    while (done < budget) {
        DeferredWork* work;
        {
            x86::IrqGuard guard;
            work = cpu.deferred.take();
        }
        if (!work) break;
        work->callback(work->context);
        { x86::IrqGuard guard; cpu.deferred.complete(*work); }
        ++done;
    }
    { x86::IrqGuard guard; thread::set_deferred(false); }
    if (bootstrap) preempt::enable();
    return done;
}
}

namespace kernel::x86 {
namespace {
struct WorkProbe { irq::DeferredWork* work; unsigned calls; bool ok; };
WorkProbe* active_probe;
void count_work(void* context) {
    auto& probe = *static_cast<WorkProbe*>(context);
    ++probe.calls;
    probe.ok &= current_cpu().interrupt_depth == 0 && current_cpu().draining_work;
    probe.ok &= irq::drain_deferred(1) == 0;
    if (probe.calls == 1) probe.ok &= irq::defer(*probe.work) == irq::Submit::queued;
}
void queue_from_interrupt(InterruptFrame&) {
    active_probe->ok &= current_cpu().interrupt_depth == 1;
    active_probe->ok &= irq::defer(*active_probe->work) == irq::Submit::queued;
    active_probe->ok &= irq::defer(*active_probe->work) == irq::Submit::coalesced;
    active_probe->ok &= irq::drain_deferred(1) == 0;
}
}
bool foundations_self_test() {
    if (&current_cpu() != &bsp || bsp.self != &bsp || interrupts_enabled()) return false;
    const auto outer = irq_save();
    const auto inner = irq_save();
    irq_restore(inner);
    if (interrupts_enabled()) return false;
    irq_restore(outer);
    if (interrupts_enabled()) return false;
    WorkProbe probe{nullptr, 0, true};
    irq::DeferredWork work(count_work, &probe);
    probe.work = &work;
    active_probe = &probe;
    if (!set_interrupt_handler(0xf0, queue_from_interrupt)) return false;
    asm volatile("int $0xf0" : : : "memory");
    set_interrupt_handler(0xf0, nullptr);
    active_probe = nullptr;
    const bool first = irq::drain_deferred(0) == 0 && irq::drain_deferred(1) == 1 &&
                       probe.calls == 1 && bsp.deferred.pending() == 1;
    const bool second = irq::drain_deferred(1) == 1 && probe.calls == 2 && !bsp.deferred.pending();
    return first && second && probe.ok && !interrupts_enabled();
}
}
