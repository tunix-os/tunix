// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/clock.hpp>
#include <new>
#include <kernel/posix_timer.hpp>
#include <kernel/tuning.hpp>
#include <kernel/apic.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/debug.hpp>
#include <kernel/smp.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>

namespace kernel::clock {
namespace {
volatile uint64_t* hpet;
volatile uint32_t* pm_memory;
uint16_t pm_port;

// Reference counters are the calibration and fallback authority. Short
// counters need shared wrap extension; a 64-bit HPET only needs an origin.
uint64_t reference_hz, reference_mask, previous, extended;
Scale reference_scale, tsc_scale;
SpinLock reference_lock;
bool tsc_qualified;
uint64_t tsc_hz;

// The common TSC epoch becomes immutable before common_ready is published.
// Readers acquire that publication before using the epoch and scale.
uint64_t reference_origin, common_cycles, common_ns;
bool common_ready = false;
tunix::clock::Page published;
uint64_t extra_physical = 0;
tunix::clock::Floor* extra_floors = nullptr;
SpinLock publication_lock;

bool unreliable_hpet() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    if (a < 5 || b != 0x756e6547 || d != 0x49656e69 || c != 0x6c65746e)
        return false;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    // A virtual HPET is not the host's timer. Do not probe an optional host
    // package MSR in a guest, even when native MONITOR is passed through.
    if ((c & (1u << 31)) || !(c & (1u << 3)))
        return false;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(5), "c"(0));
    if ((c & 3) != 3 || !(d & 0xf0000000u))
        return false;
    // Intel PC10-capable packages can stop HPET. The ACPI PM timer remains
    // the reference; invariant TSC still undergoes the usual qualification.
    return (x86::rdmsr(0xe2) & 15) >= 8;
}

uint64_t raw_reference() {
    if (hpet)
        return hpet[0xf0 / 8] & reference_mask;
    return (pm_memory ? *pm_memory : x86::in32(pm_port)) & reference_mask;
}

// Short counters use the reference lock for wrap extension. Read a raw value
// under that lock before calling this helper, so observations stay ordered.
uint64_t reference_ns(uint64_t raw) {
    if (reference_mask == UINT64_MAX)
        return reference_scale.ns(raw - reference_origin);
    extended += (raw - previous) & reference_mask;
    previous = raw;
    return reference_scale.ns(extended);
}

bool advancing() {
    const auto first = raw_reference();
    for (unsigned i = 0; i < 1000000; ++i) {
        if (raw_reference() != first)
            return true;
        x86::pause();
    }
    return false;
}
}

uint64_t tsc() {
    uint32_t a, d, c;
    // RDTSCP is part of the admitted CPU contract.
    asm volatile("rdtscp; lfence" : "=a"(a), "=d"(d), "=c"(c) : : "memory");
    return a | uint64_t(d) << 32;
}

uint64_t reference_now() {
    // A 64-bit HPET needs neither wrap extension nor a shared write/lock.
    if (reference_mask == UINT64_MAX)
        return reference_ns(raw_reference());
    LockedIrq guard(reference_lock);
    return reference_ns(raw_reference());
}

void delay(uint64_t ns) {
    const auto begin = reference_now();
    for (uint64_t tries = 0; tries < 100000000; ++tries) {
        if (reference_now() - begin >= ns)
            return;
        x86::pause();
    }
    debug::panic("clock", "reference counter stalled");
}

// Prefer HPET, otherwise use the ACPI PM timer. Calibrate TSC against three
// reference windows and admit it only when frequency and capability agree.
bool initialize() {
    const auto& p = acpi::platform();
    const bool exclude_hpet = p.hpet_count && unreliable_hpet();
    if (exclude_hpet)
        KLOG(info, "clock", "HPET excluded: Intel PC10 enabled; using ACPI PM reference");
    if (p.hpet_count && !exclude_hpet) {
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
                hpet[0xf0 / 8] = 0;
                hpet[0x10 / 8] = 1; // Main counter on, legacy replacement off.
                if (!advancing())
                    hpet = nullptr;
            } else
                hpet = nullptr;
            if (!hpet)
                memory::unmap_device(mapping);
        }
    }

    if (!hpet) {
        const auto timer = p.pm_timer;
        if (!timer.address)
            return false;
        if (timer.space == 1)
            pm_port = timer.address;
        else {
            const auto mapping = memory::map_device({timer.address & ~4095ull},
                                                    ((timer.address & 4095) + 4 + 4095) / 4096);
            if (!mapping.base)
                return false;
            pm_memory = reinterpret_cast<volatile uint32_t*>(
                reinterpret_cast<uintptr_t>(mapping.base) + (timer.address & 4095));
            if (timer.address & 3)
                return false;
        }
        reference_hz = 3579545;
        reference_mask = p.pm_timer_32bit ? UINT32_MAX : 0xffffff;
        if (!advancing())
            return false;
    }

    if (!reference_scale.initialize(reference_hz))
        return false;
    reference_origin = previous = raw_reference();
    extended = 0;

    initialize_realtime();

    uint64_t samples[3];
    for (auto& frequency : samples) {
        const auto start = reference_now(), cycles = tsc();
        delay(5000000);
        const auto end_cycles = tsc(), end = reference_now();
        if (end <= start || end_cycles <= cycles)
            return false;
        frequency = (end_cycles - cycles) * 1000000000ull / (end - start);
    }
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = i + 1; j < 3; ++j)
            if (samples[j] < samples[i]) {
                auto v = samples[j];
                samples[j] = samples[i];
                samples[i] = v;
            }
    tsc_hz = samples[1];
    KLOG(info, "clock", "TSC calibration min=%u median=%u max=%u Hz", samples[0], samples[1],
         samples[2]);

    auto& caps = x86::current_cpu().capabilities;
    tsc_qualified = caps.invariant_tsc && samples[2] - samples[0] < tsc_hz / 50;
    if (caps.crystal_hz && caps.tsc_numerator && caps.tsc_denominator) {
        const auto enumerated =
            uint64_t(caps.crystal_hz) * caps.tsc_numerator / caps.tsc_denominator;
        const auto difference = enumerated > tsc_hz ? enumerated - tsc_hz : tsc_hz - enumerated;
        if (difference < tsc_hz / 20)
            tsc_hz = enumerated;
        else
            tsc_qualified = false;
    }
    if (!tsc_scale.initialize(tsc_hz))
        tsc_qualified = false;
#ifdef TUNIX_FORCE_REFERENCE_CLOCK
    tsc_qualified = false;
#endif
    KLOG(info, "clock", "reference=%s hz=%u source=%s tsc-hz=%u", hpet ? "HPET" : "ACPI-PM",
         reference_hz, tsc_qualified ? "invariant-TSC" : "reference", tsc_hz);
    return true;
}

uint64_t startup_watchdog_ns() {
    const auto& bsp = x86::current_cpu();
    if (bsp.use_tsc)
        return tsc_scale.ns(tsc() - bsp.tsc_epoch);
    return reference_now();
}

// Every CPU separately checks TSC rate and LAPIC countdown frequency.
// Event hardware remains local even when all clocks later share one TSC epoch.
bool initialize_local(CalibrationProgress progress) {
    auto mark = [progress](const char* stage) {
        if constexpr (TUNIX_HARDWARE_SURVEY)
            if (progress)
                progress(stage);
    };
    mark("LAPIC timer setup");
    auto& cpu = x86::current_cpu();
    apic::write(0x320, (1u << 16) | apic::timer_vector);
    apic::write(0x3e0, 3); // Divide by 16; frequency below includes this divider.

    // Sample both counters around the same reference read. A firmware pause
    // or another CPU holding the wrap-extension lock can otherwise inflate
    // only the reference interval and falsely halve the apparent TSC rate.
    struct Sample {
        uint64_t ns, cycles, width;
        uint32_t lapic;
    };

    auto sample = [&mark] {
        auto read = [&mark] {
            mark("reference counter read");
            const auto before = tsc();
            const auto raw = raw_reference();
            const auto lapic = apic::read(0x390);
            const auto after = tsc();
            return Sample{reference_ns(raw), before + (after - before) / 2, after - before, lapic};
        };
        if (reference_mask == UINT64_MAX)
            return read();
        // Other CPUs may be busy polling the wrapping PM timer during AP
        // bring-up. Waiting for its lock precedes both hardware samples.
        mark("reference lock");
        LockedIrq guard(reference_lock);
        return read();
    };
    uint64_t measured_tsc = 0;
    uint64_t bracket_ticks = UINT64_MAX;
    bool precise = false;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        mark("LAPIC countdown start");
        apic::write(0x380, UINT32_MAX);
        const auto start = sample();
        mark("5ms reference wait");
        delay(5000000);
        const auto end = sample();
        mark("LAPIC countdown stop");
        apic::write(0x380, 0);
        if (end.ns <= start.ns || end.cycles <= start.cycles || start.lapic <= end.lapic)
            continue;
        const auto ns = end.ns - start.ns;
        cpu.lapic_hz = uint64_t(start.lapic - end.lapic) * 1000000000ull / ns;
        measured_tsc = (end.cycles - start.cycles) * 1000000000ull / ns;
        // The same bounded reference sample establishes the local epoch. An
        // unrelated, pre-calibration read pair can straddle a firmware pause.
        cpu.clock_epoch = end.ns;
        cpu.tsc_epoch = end.cycles;
        bracket_ticks = end.width;
        precise = start.width < tsc_hz / 20000 && end.width < tsc_hz / 20000;
        if (precise)
            break;
    }
    const auto difference = measured_tsc > tsc_hz ? measured_tsc - tsc_hz : tsc_hz - measured_tsc;
    cpu.use_tsc =
        tsc_qualified && cpu.capabilities.invariant_tsc && precise && difference <= tsc_hz / 50;
    cpu.deadline_timer = cpu.use_tsc && cpu.capabilities.tsc_deadline;
#ifdef TUNIX_FORCE_COUNTDOWN
    cpu.deadline_timer = false;
#endif
    mark("calibration log");
    KLOG(info, "clock", "local TSC bracket-ticks=%u measured-hz=%u accepted=%u", bracket_ticks,
         measured_tsc, uint64_t(cpu.use_tsc));
    if (cpu.lapic_hz < 10000)
        return false;
    // The selected backend is immutable after calibration. Program its LVT
    // mode once, before the timer core owns all subsequent event updates.
    mark("LAPIC event mode");
    apic::write(0x320, (cpu.deadline_timer ? 2u << 17 : 0) | apic::timer_vector);
    asm volatile("mfence" : : : "memory"); // Order xAPIC MMIO before deadline WRMSR.
    return true;
}

void configure_userspace(bool enabled) {
    LockedIrq guard(publication_lock);
    const auto wall =
        __atomic_load_n(&published.flags, __ATOMIC_RELAXED) & tunix::clock::realtime_valid;
    const auto source = enabled && common_tsc() ? tunix::clock::qualified_tsc : 0;
    __atomic_store_n(&published.flags, wall | source, __ATOMIC_RELEASE);
}

namespace {
void publish_wall_time(uint64_t epoch, uint64_t origin) {
    // Serialize writers with fast-clock policy updates. Readers use the same
    // sequence protocol as the userspace TSC conversion.
    __atomic_add_fetch(&published.sequence, uint64_t(1), __ATOMIC_SEQ_CST);
    __atomic_store_n(&published.realtime_epoch, epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&published.realtime_origin, origin, __ATOMIC_RELAXED);
    __atomic_fetch_or(&published.flags, tunix::clock::realtime_valid, __ATOMIC_RELAXED);
    __atomic_add_fetch(&published.sequence, uint64_t(1), __ATOMIC_RELEASE);
}
}

void initialize_wall_time(uint64_t epoch, uint64_t origin) {
    publish_wall_time(epoch, origin); // BSP only, before any page mappings.
}

void set_realtime(uint64_t epoch) {
    // Preserve clock-step ordering through the wake pass. Release the shared
    // clock publication lock before entering any wait-queue lock.
    static constinit thread::Mutex step;
    if (!step.lock())
        debug::panic("clock", "wall clock update outside thread context");
    uint64_t previous = 0, generation;
    bool previous_valid;
    {
        LockedIrq guard(publication_lock);
        const auto at = now();
        const auto old_epoch = __atomic_load_n(&published.realtime_epoch, __ATOMIC_RELAXED);
        const auto origin = __atomic_load_n(&published.realtime_origin, __ATOMIC_RELAXED);
        const auto elapsed = at < origin ? 0 : at - origin;
        previous_valid =
            (__atomic_load_n(&published.flags, __ATOMIC_RELAXED) & tunix::clock::realtime_valid) &&
            elapsed <= UINT64_MAX - old_epoch;
        if (previous_valid)
            previous = old_epoch + elapsed;
        publish_wall_time(epoch, at);
        generation = realtime_generation();
    }
    thread::recheck_realtime_waiters(generation, previous_valid, previous, epoch);
    user::recheck_realtime_timers(generation, previous_valid, previous, epoch);
    step.unlock();
}

uint64_t realtime_generation() {
    return __atomic_load_n(&published.sequence, __ATOMIC_ACQUIRE);
}

bool realtime_sample(RealtimeSample& output) {
    for (;;) {
        const auto sequence = __atomic_load_n(&published.sequence, __ATOMIC_ACQUIRE);
        if (sequence & 1) {
            asm volatile("pause");
            continue;
        }
        const auto flags = __atomic_load_n(&published.flags, __ATOMIC_RELAXED);
        const auto epoch = __atomic_load_n(&published.realtime_epoch, __ATOMIC_RELAXED);
        const auto origin = __atomic_load_n(&published.realtime_origin, __ATOMIC_RELAXED);
        const auto current = now();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (sequence != __atomic_load_n(&published.sequence, __ATOMIC_RELAXED))
            continue;
        // A remote CPU can sample just below a freshly installed anchor
        // within clocksource qualification error. Return the anchor until
        // its local sample catches up.
        const auto elapsed = current < origin ? 0 : current - origin;
        if (!(flags & tunix::clock::realtime_valid) || elapsed > UINT64_MAX - epoch)
            return false;
        output = {epoch + elapsed, current < origin ? origin : current, sequence};
        return true;
    }
}

bool realtime(uint64_t& output) {
    RealtimeSample sample;
    if (!realtime_sample(sample))
        return false;
    output = sample.wall;
    return true;
}

const tunix::clock::Page& user_page() {
    return published;
}

bool prepare_cpu_floors(unsigned cpus) {
    if (cpus <= tunix::clock::maximum_cpus)
        return true;
    const size_t bytes = size_t(cpus - tunix::clock::maximum_cpus) * sizeof(tunix::clock::Floor);
    const auto pages = (bytes + memory::page_size - 1) / memory::page_size;
    extra_physical = memory::pages.allocate(pages);
    if (!extra_physical)
        return false;
    extra_floors = static_cast<tunix::clock::Floor*>(memory::physical_pointer({extra_physical}));
    // Every mapped byte is userspace-readable, including trailing page padding.
    for (size_t i = 0; i < pages * memory::page_size / sizeof(*extra_floors); ++i)
        new (extra_floors + i) tunix::clock::Floor{};
    published.extra_floor_bytes = pages * memory::page_size;
    return true;
}

uint64_t extra_floors_physical() {
    return extra_physical;
}

uint64_t clamp_cpu_floor(unsigned cpu, uint64_t candidate) {
    // This is the canonical CPU floor, not a periodically copied approximation.
    // Cache-line ownership stays local; readers in userspace have no write alias.
    auto& floor = cpu < tunix::clock::maximum_cpus
                      ? published.floors[cpu].ns
                      : extra_floors[cpu - tunix::clock::maximum_cpus].ns;
    const auto previous = __atomic_load_n(&floor, __ATOMIC_RELAXED);
    if (candidate < previous)
        candidate = previous;
    __atomic_store_n(&floor, candidate, __ATOMIC_RELAXED);
    return candidate;
}

uint64_t now() {
    x86::IrqGuard guard;
    const auto value =
        common_tsc() ? common_ns + tsc_scale.ns(tsc() - common_cycles) : reference_now();
    // Local floors cover qualification uncertainty and migration without a
    // globally contended cache line. Strict cross-CPU ordering uses reference_now.
    return thread::clamp_time(value);
}

uint64_t resolution_ns() {
    const auto hz = common_tsc() ? tsc_hz : reference_hz;
    return hz ? (1000000000ull + hz - 1) / hz : 1000000000ull;
}

uint64_t common_tsc_frequency() {
    return common_tsc() ? tsc_hz : 0;
}

bool common_tsc() {
    return __atomic_load_n(&common_ready, __ATOMIC_ACQUIRE);
}

// Invariant rate alone does not prove cross-CPU agreement. Bracket remote
// samples before publishing one common epoch; only imprecise latency samples retry.
void finalize() {
    bool valid = tsc_qualified;
    if (!valid)
        KLOG(warning, "clock", "common TSC rejected: BSP rate qualification");
    uint64_t worst_round_trip = 0;
    for (unsigned cpu = 0; valid && cpu < smp::online_count(); ++cpu) {
        valid = x86::cpu_at({cpu}).use_tsc;
        if (!valid)
            KLOG(warning, "clock", "common TSC rejected: local qualification cpu=%u",
                 uint64_t(cpu));
        if (!valid || !cpu)
            continue;
        TscQualification samples;
        while (samples.pending()) {
            uint64_t before, remote, after;
            const auto limit = tsc_hz / 20000; // <=50 us, unchanged admission bound.
            const bool completed = smp::sample_tsc({cpu}, limit, before, remote, after);
            const auto elapsed = after >= before ? after - before : UINT64_MAX;
            if (elapsed > worst_round_trip)
                worst_round_trip = elapsed;
            samples.sample(completed, before, remote, after, limit);
            // Log only after the measured bracket; screen I/O must not distort it.
            if (samples.rejected) {
                const char* reason = !completed        ? "IPI-call"
                                     : after < before  ? "sender-backward"
                                     : remote < before ? "remote-behind"
                                                       : "remote-ahead";
                KLOG(warning, "clock", "common TSC rejected: %s cpu=%u attempt=%u", reason,
                     uint64_t(cpu), uint64_t(samples.attempts));
                KLOG(warning, "clock", "TSC bracket before=%u remote=%u after=%u limit=%u", before,
                     remote, after, limit);
            }
        }
        valid = samples.qualified();
        KLOG(info, "clock", "common TSC samples cpu=%u accepted=%u late=%u attempts=%u",
             uint64_t(cpu), uint64_t(samples.accepted), uint64_t(samples.late),
             uint64_t(samples.attempts));
        if (!valid && !samples.rejected)
            KLOG(warning, "clock", "common TSC rejected: latency budget cpu=%u", uint64_t(cpu));
    }
    if (valid) {
        const auto before = reference_now();
        common_cycles = tsc();
        const auto after = reference_now();
        valid = after >= before && after - before <= 50000;
        common_ns = before + (after - before) / 2;
        if (!valid)
            KLOG(warning, "clock", "common TSC rejected: epoch reference before=%u after=%u",
                 before, after);
    }
    KLOG(info, "clock", "common TSC worst-round-trip-ticks=%u limit=%u", worst_round_trip,
         tsc_hz / 20000);
    // Boot-only metadata publication. Sequence remains available for future
    // clocksource changes; readers never consume a partially changed epoch.
    __atomic_add_fetch(&published.sequence, uint64_t(1), __ATOMIC_SEQ_CST);
    published.cpus = smp::online_count();
    published.cycles = common_cycles;
    published.nanoseconds = common_ns;
    published.multiplier = tsc_scale.multiplier;
    if (valid && tuning::get(tuning::fast_clock))
        published.flags |= tunix::clock::qualified_tsc;
    __atomic_add_fetch(&published.sequence, uint64_t(1), __ATOMIC_RELEASE);
    __atomic_store_n(&common_ready, valid, __ATOMIC_RELEASE);
    KLOG(info, "clock", "common source=%s reference-reads=%s",
         valid ? "validated-TSC" : "reference",
         reference_mask == UINT64_MAX ? "read-only" : "locked-wrap-extension");
}

uint64_t maintenance_deadline() {
    // Extending a short reference requires sampling before wrap, even if TSC
    // is the clocksource. Also bounds timer rechecks for long deadlines.
    return reference_mask == UINT64_MAX ? UINT64_MAX : now() + 100000000;
}

void disarm_event() {
    if (x86::current_cpu().deadline_timer)
        x86::wrmsr(0x6e0, 0);
    else
        apic::write(0x380, 0);
}

// Convert an absolute software deadline into this CPU's selected one-shot
// event backend. Clamp distant deadlines to keep maintenance and rechecks bounded.
void arm_event(uint64_t deadline) {
    auto& cpu = x86::current_cpu();
    const auto current = now();
    uint64_t delta = deadline > current ? deadline - current : 1;
    if (delta > 100000000)
        delta = 100000000;
    if (cpu.deadline_timer) {
        const auto ticks = delta * tsc_hz / 1000000000ull;
        x86::wrmsr(0x6e0, tsc() + (ticks ? ticks : 1));
    } else {
        auto ticks = delta * cpu.lapic_hz / 1000000000ull;
        if (!ticks)
            ticks = 1;
        if (ticks > UINT32_MAX)
            ticks = UINT32_MAX;
        apic::write(0x380, ticks);
    }
}

volatile uint64_t* hpet_registers() {
    return hpet;
}

uint64_t hpet_frequency() {
    return hpet ? reference_hz : 0;
}
}
