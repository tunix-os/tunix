#include <kernel/clock.hpp>
#include <kernel/apic.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/debug.hpp>
namespace kernel::clock {
namespace {
volatile uint64_t* hpet;
volatile uint32_t* pm_memory;
uint16_t pm_port;
uint64_t reference_hz, reference_mask, previous, extended;
Scale reference_scale, tsc_scale;
SpinLock reference_lock;
bool tsc_qualified;
uint64_t tsc_hz;
uint64_t raw_reference() {
    if (hpet) return hpet[0xf0 / 8] & reference_mask;
    return (pm_memory ? *pm_memory : x86::in32(pm_port)) & reference_mask;
}
bool advancing() {
    const auto first = raw_reference();
    for (unsigned i = 0; i < 1000000; ++i) {
        if (raw_reference() != first) return true;
        x86::pause();
    }
    return false;
}
}
uint64_t tsc() {
    uint32_t a, d, c;
    if (x86::current_cpu().capabilities.rdtscp)
        asm volatile("rdtscp; lfence" : "=a"(a), "=d"(d), "=c"(c) : : "memory");
    else {
        uint32_t b;
        asm volatile("cpuid; rdtsc" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0) : "memory");
        uint32_t after_a, after_b, after_c, after_d;
        asm volatile("cpuid" : "=a"(after_a), "=b"(after_b), "=c"(after_c), "=d"(after_d) : "a"(0) : "memory");
    }
    return a | uint64_t(d) << 32;
}
uint64_t reference_now() {
    LockedIrq guard(reference_lock);
    const auto raw = raw_reference();
    extended += (raw - previous) & reference_mask;
    previous = raw;
    return reference_scale.ns(extended);
}
void delay(uint64_t ns) {
    const auto begin = reference_now();
    for (uint64_t tries = 0; tries < 100000000; ++tries) {
        if (reference_now() - begin >= ns) return;
        x86::pause();
    }
    debug::panic("clock", "reference counter stalled");
}
bool initialize() {
    const auto& p = acpi::platform();
    if (p.hpet_count) {
        const auto mapping = memory::map_device({p.hpets[0].registers.address}, 1);
        if (mapping.base) {
            hpet = static_cast<volatile uint64_t*>(mapping.base);
            const auto cap = hpet[0], period = cap >> 32;
            if (period && period <= 100000000 && (cap & 255)) {
                reference_hz = 1000000000000000ull / period;
                reference_mask = cap & (1u << 13) ? UINT64_MAX : UINT32_MAX;
                hpet[0x10 / 8] = 0;
                for (unsigned i = 0; i <= ((cap >> 8) & 31); ++i) {
                    const auto index = (0x100 + i * 0x20) / 8;
                    hpet[index] = hpet[index] & ~uint64_t((1u << 2) | (1u << 3) | (1u << 14));
                }
                hpet[0xf0 / 8] = 0; hpet[0x10 / 8] = 1; // Main counter on, legacy replacement off.
                if (!advancing()) hpet = nullptr;
            } else hpet = nullptr;
            if (!hpet) memory::unmap_device(mapping);
        }
    }
    if (!hpet) {
        const auto timer = p.pm_timer;
        if (!timer.address) return false;
        if (timer.space == 1) pm_port = timer.address;
        else {
            const auto mapping = memory::map_device({timer.address & ~4095ull}, ((timer.address & 4095) + 4 + 4095) / 4096);
            if (!mapping.base) return false;
            pm_memory = reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uintptr_t>(mapping.base) + (timer.address & 4095));
            if (timer.address & 3) return false;
        }
        reference_hz = 3579545;
        reference_mask = p.pm_timer_32bit ? UINT32_MAX : 0xffffff;
        if (!advancing()) return false;
    }
    if (!reference_scale.initialize(reference_hz)) return false;
    previous = raw_reference(); extended = 0;
    uint64_t samples[3];
    for (auto& frequency : samples) {
        const auto start = reference_now(), cycles = tsc();
        delay(5000000);
        const auto end_cycles = tsc(), end = reference_now();
        if (end <= start || end_cycles <= cycles) return false;
        frequency = (end_cycles - cycles) * 1000000000ull / (end - start);
    }
    for (unsigned i = 0; i < 3; ++i) for (unsigned j = i + 1; j < 3; ++j)
        if (samples[j] < samples[i]) { auto v = samples[j]; samples[j] = samples[i]; samples[i] = v; }
    tsc_hz = samples[1];
    auto& caps = x86::current_cpu().capabilities;
    tsc_qualified = caps.invariant_tsc && samples[2] - samples[0] < tsc_hz / 50;
    if (caps.crystal_hz && caps.tsc_numerator && caps.tsc_denominator) {
        const auto enumerated = uint64_t(caps.crystal_hz) * caps.tsc_numerator / caps.tsc_denominator;
        const auto difference = enumerated > tsc_hz ? enumerated - tsc_hz : tsc_hz - enumerated;
        if (difference < tsc_hz / 20) tsc_hz = enumerated;
        else tsc_qualified = false;
    }
    if (!tsc_scale.initialize(tsc_hz)) tsc_qualified = false;
#ifdef TUNIX_FORCE_REFERENCE_CLOCK
    tsc_qualified = false;
#endif
    KLOG(info, "clock", "reference=%s hz=%u source=%s tsc-hz=%u", hpet ? "HPET" : "ACPI-PM",
         reference_hz, tsc_qualified ? "invariant-TSC" : "reference", tsc_hz);
    return true;
}
bool initialize_local() {
    auto& cpu = x86::current_cpu();
    // Anchor each CPU to the common reference. Threads are CPU-affine; epoch
    // uncertainty is bounded by the two reference reads, never assumed zero.
    const auto first = reference_now();
    cpu.tsc_epoch = tsc();
    const auto last = reference_now();
    cpu.clock_epoch = first + (last - first) / 2;
    cpu.use_tsc = tsc_qualified && cpu.capabilities.invariant_tsc && last - first < 50000;
    cpu.deadline_timer = cpu.use_tsc && cpu.capabilities.tsc_deadline;
#ifdef TUNIX_FORCE_COUNTDOWN
    cpu.deadline_timer = false;
#endif
    apic::write(0x320, (1u << 16) | apic::timer_vector);
    apic::write(0x3e0, 3); // Divide by 16; frequency below includes this divider.
    apic::write(0x380, UINT32_MAX);
    const auto start = reference_now(), cycle_start = tsc(); delay(5000000);
    const auto cycle_end = tsc();
    const auto elapsed = UINT32_MAX - apic::read(0x390);
    const auto ns = reference_now() - start;
    apic::write(0x380, 0);
    if (!elapsed || !ns) return false;
    cpu.lapic_hz = uint64_t(elapsed) * 1000000000ull / ns;
    const auto measured_tsc = (cycle_end - cycle_start) * 1000000000ull / ns;
    const auto difference = measured_tsc > tsc_hz ? measured_tsc - tsc_hz : tsc_hz - measured_tsc;
    if (difference > tsc_hz / 50) { cpu.use_tsc = false; cpu.deadline_timer = false; }
    return cpu.lapic_hz >= 10000;
}
uint64_t now() {
    preempt::Guard pin; // Epoch and TSC must be read on the same CPU.
    const auto& cpu = x86::current_cpu();
    const auto value = cpu.use_tsc ? cpu.clock_epoch + tsc_scale.ns(tsc() - cpu.tsc_epoch) : reference_now();
    static uint64_t latest;
    auto seen = __atomic_load_n(&latest, __ATOMIC_RELAXED);
    while (seen < value && !__atomic_compare_exchange_n(&latest, &seen, value, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return seen > value ? seen : value; // Migration cannot move monotonic time backwards.

}
uint64_t maintenance_deadline() {
    // Extending a short reference requires sampling before wrap, even if TSC
    // is the clocksource. Also bounds timer rechecks for long deadlines.
    return reference_mask == UINT64_MAX ? UINT64_MAX : now() + 100000000;
}
void disarm_event() {
    if (x86::current_cpu().deadline_timer) x86::wrmsr(0x6e0, 0);
    else apic::write(0x380, 0);
}
void arm_event(uint64_t deadline) {
    auto& cpu = x86::current_cpu();
    const auto current = now();
    uint64_t delta = deadline > current ? deadline - current : 1;
    if (delta > 100000000) delta = 100000000;
    if (cpu.deadline_timer) {
        apic::write(0x320, (2u << 17) | apic::timer_vector);
        asm volatile("mfence" : : : "memory"); // xAPIC MMIO must precede deadline WRMSR.
        const auto ticks = delta * tsc_hz / 1000000000ull;
        x86::wrmsr(0x6e0, tsc() + (ticks ? ticks : 1));
    } else {
        auto ticks = delta * cpu.lapic_hz / 1000000000ull;
        if (!ticks) ticks = 1;
        if (ticks > UINT32_MAX) ticks = UINT32_MAX;
        apic::write(0x320, apic::timer_vector);
        apic::write(0x380, ticks);
    }
}
volatile uint64_t* hpet_registers() { return hpet; }
uint64_t hpet_frequency() { return hpet ? reference_hz : 0; }
}
