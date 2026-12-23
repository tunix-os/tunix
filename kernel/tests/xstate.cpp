// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_bitmap.hpp>
#include <kernel/thread.hpp>
#include <kernel/xstate.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>
#include <kernel/x86_io.hpp>
#if TUNIX_SELF_TESTS
namespace kernel::thread {
namespace {

// Offsets are consumed by xstate_test.S and checked below. Images and
// register seeds stay alive until every created worker is finished and reaped.
struct Probe {
    uint8_t* initial;
    uint8_t* expected;
    uint8_t* observed;
    uint64_t* peer;
    uint64_t* own;
    uint64_t features;
    uint64_t fs, gs;
    uint64_t mmx;
    uint64_t counters[2]{};
    uint32_t cpu, slot;
    bool ok;
};

static_assert(offsetof(Probe, features) == 40 && offsetof(Probe, mmx) == 64);
OwnedArray<Probe> probes;

struct alignas(64) ImageBlock {
    uint8_t bytes[64];
};

OwnedArray<ImageBlock> images;
OwnedArray<Thread*> workers;
OwnedArray<x86::CpuBitmap> destinations;
extern "C" bool x86_simd_probe(Probe*);

void store16(uint8_t* p, uint16_t n) {
    p[0] = n;
    p[1] = n >> 8;
}

void store32(uint8_t* p, uint32_t n) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = n >> (8 * i);
}

void fill(uint8_t* p, size_t bytes, uint64_t seed) {
    for (size_t i = 0; i < bytes / 8; ++i) {
        // Distinct normal doubles and integer lane bits on every CPU/thread.
        const uint64_t n = 0x3ff0000000000000ull | ((seed + i) << 24);
        for (unsigned j = 0; j < 8; ++j)
            p[i * 8 + j] = n >> (8 * j);
    }
}

bool equal(const Probe& p, size_t offset, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i)
        if (p.expected[offset + i] != p.observed[offset + i]) {
            KLOG(error, "xstate", "CPU=%u thread=%u mode=%u mismatch byte=%u expected=%x got=%x",
                 uint64_t(p.cpu), uint64_t(p.slot), p.mmx, uint64_t(offset + i),
                 uint64_t(p.expected[offset + i]), uint64_t(p.observed[offset + i]));
            return false;
        }
    return true;
}

// Compiler-generated SSE2 arithmetic, with live values across ordinary C++
// yield/sleep calls. Exact binary fractions avoid tolerance-dependent tests.
[[gnu::noinline]] bool compiled_math(uint64_t seed) {
    using Pair = double __attribute__((vector_size(16)));
    Pair value{double(seed), double(seed + 1)};
    for (unsigned i = 0; i < 16384; ++i) {
        value += Pair{0.5, 0.25};
        if (!(i & 1023))
            yield();
    }
    if (!sleep_until(clock::now() + 1000000))
        return false;
    return value[0] == double(seed) + 8192.0 && value[1] == double(seed + 1) + 4096.0;
}

void clobber(x86::InterruptFrame&) {
    // Deliberately use the FP/vector state in a C++ interrupt handler.
    uint32_t mxcsr;
    uint16_t fcw;
    asm volatile("stmxcsr %0; fnstcw %1" : "=m"(mxcsr), "=m"(fcw));
    if (mxcsr != 0x1f80 || fcw != 0x37f)
        debug::panic("xstate", "handler inherited thread FP controls");
    asm volatile("fninit; fld1; pxor %%xmm0,%%xmm0; pxor %%xmm15,%%xmm15"
                 :
                 :
                 : "xmm0", "xmm15", "st", "memory");
}

void nested_clobber(x86::InterruptFrame& f) {
    clobber(f);
    asm volatile("int $0xf5" : : : "memory");
}

// Compare architectural components instead of whole images: reserved bytes
// and vendor-specific legacy instruction pointers are not preservation promises.
void run(void* pointer) {
    auto& p = *static_cast<Probe*>(pointer);
    p.ok = compiled_math(p.slot + 1);
    if (!p.ok)
        KLOG(error, "xstate", "compiled math/sleep failed slot=%u", uint64_t(p.slot));
    for (unsigned mode = 0; mode < 2; ++mode) {
        p.mmx = mode;
        p.own = &p.counters[mode];
        p.peer = &probes[p.slot ^ 1].counters[mode];
        const auto registers_ok = x86_simd_probe(&p);
        if (!registers_ok)
            KLOG(error, "xstate", "GPR/TLS probe failed slot=%u mode=%u", uint64_t(p.slot), p.mmx);
        p.ok &= registers_ok;
        // Architectural state only: skip reserved bytes and instruction/data
        // pointer fields with vendor-specific legacy FXSAVE behavior.
        p.ok &= equal(p, 0, 5) && equal(p, 24, 4) && equal(p, 160, 256);
        for (unsigned i = 0; i < 8; ++i)
            p.ok &= equal(p, 32 + i * 16, 10);
        for (unsigned i = 2; i < 8; ++i)
            if (x86::xstate::mask() & (1ull << i))
                p.ok &= equal(p, x86::xstate::component_offset(i), x86::xstate::component_bytes(i));
    }
}
}

bool extended_state_self_test(bool migrate) {
    const auto cpus = smp::online_count();
    const auto blocks = (x86::xstate::bytes() + 63) / 64;
    if (!probes.allocate(size_t(cpus) * 2) || !workers.allocate(size_t(cpus) * 2) ||
        !destinations.allocate(cpus) || cpus > SIZE_MAX / 6 / blocks ||
        !images.allocate(size_t(cpus) * 6 * blocks))
        return false;
    for (unsigned cpu = 0; cpu < cpus; ++cpu) {
        if (!destinations[cpu].configure(cpus))
            return false;
        destinations[cpu].set(cpu);
    }
    for (uint32_t cpu = 0; cpu < cpus; ++cpu) {
        if (!smp::call(
                {cpu},
                [](void*) {
                    x86::set_interrupt_handler(0xf4, nested_clobber, x86::HandlerState::simd);
                    x86::set_interrupt_handler(0xf5, clobber, x86::HandlerState::simd);
                    x86::set_interrupt_handler(
                        0xf6,
                        [](x86::InterruptFrame&) {
                            const auto next =
                                (x86::current_cpu().id.value + 1) % smp::online_count();
                            if (!set_affinity(*current(), destinations[next]))
                                debug::panic("xstate", "migration request failed");
                        },
                        x86::HandlerState::simd);
                },
                nullptr))
            return false;
    }
    // Migrating probes can arrive on any CPU as soon as they are published.
    // Install every destination handler before creating the first worker.
    for (uint32_t cpu = 0; cpu < cpus; ++cpu) {
        for (unsigned local = 0; local < 2; ++local) {
            const auto slot = cpu * 2 + local;
            auto& p = probes[slot];
            p.cpu = cpu;
            p.slot = slot;
            const auto first = size_t(slot) * 3 * blocks;
            p.initial = reinterpret_cast<uint8_t*>(&images[first]);
            p.expected = reinterpret_cast<uint8_t*>(&images[first + blocks]);
            p.observed = reinterpret_cast<uint8_t*>(&images[first + blocks * 2]);
            p.features = x86::xstate::mask() | (x86::xstate::avx2() ? (1ull << 32) : 0) |
                         (migrate ? (1ull << 33) : 0);
            p.fs = 0x100000 + slot * 4096;
            p.gs = 0x200000 + slot * 4096;
            // A reused thread image contains old register values. The reset
            // must clear every extended byte without touching alignment slack.
            const size_t length = x86::xstate::bytes();
            __builtin_memset(p.initial, 0xa5, blocks * sizeof(ImageBlock));
            x86::xstate::initialize_image(p.initial);
            if (p.initial[0] != 0x7f || p.initial[1] != 3 || p.initial[24] != 0x80 ||
                p.initial[25] != 0x1f)
                return false;
            for (size_t i = x86::xstate::initial_bytes; i < blocks * sizeof(ImageBlock); ++i)
                if (p.initial[i] != (i < length ? 0 : 0xa5))
                    return false;
            store16(p.initial, 0x37f | ((local + 1) << 10));
            store32(p.initial + 24, 0x1f80 | ((local + 1) << 13));
            fill(p.initial + 160, 256, slot * 128 + 1);
            if (x86::xstate::bytes() > 512)
                p.initial[512] = x86::xstate::mask();
            for (unsigned i = 2; i < 8; ++i)
                if (x86::xstate::mask() & (1ull << i))
                    fill(p.initial + x86::xstate::component_offset(i),
                         x86::xstate::component_bytes(i), slot * 128 + i * 32);
            workers[slot] = create(run, &p, {cpu});
            if (!workers[slot]) {
                KLOG(error, "xstate", "worker admission failed slot=%u", uint64_t(slot));
                return false;
            }
        }
    }
    x86::enable_interrupts();
    const auto started = clock::reference_now();
    const auto limit = started + 5000000000ull;
    bool all;
    unsigned dispatched = 0;
    do {
        irq::drain_deferred(32);
        dispatched += run_one();
        all = true;
        for (unsigned i = 0; i < cpus * 2; ++i)
            all &= finished(*workers[i]);
        if (!all)
            x86::pause();
    } while (!all && clock::reference_now() < limit);
    x86::disable_interrupts();
    if (!all) {
        diagnose_scheduler();
        KLOG(error, "xstate", "timeout dispatches=%u current=%u preempt=%u draining=%u irq=%u",
             uint64_t(dispatched), uint64_t(current() != nullptr), uint64_t(preempt::depth()),
             uint64_t(x86::current_cpu().draining_work),
             uint64_t(x86::current_cpu().interrupt_depth));
        for (unsigned i = 0; i < cpus * 2; ++i)
            if (!finished(*workers[i]))
                KLOG(error, "xstate", "rendezvous timeout slot=%u rounds=%u/%u", uint64_t(i),
                     __atomic_load_n(&probes[i].counters[0], __ATOMIC_RELAXED),
                     __atomic_load_n(&probes[i].counters[1], __ATOMIC_RELAXED));
        return false;
    }
    KLOG(info, "xstate", "completed migration=%u elapsed-ns=%u dispatches=%u", uint64_t(migrate),
         clock::reference_now() - started, uint64_t(dispatched));
    for (unsigned i = 0; i < cpus * 2; ++i) {
        if (!probes[i].ok || !reap(*workers[i])) {
            KLOG(error, "xstate", "worker state/reap failed slot=%u state-ok=%u", uint64_t(i),
                 uint64_t(probes[i].ok));
            return false;
        }
    }
    for (uint32_t cpu = 0; cpu < cpus; ++cpu) {
        uint64_t count = 0;
        if (!smp::call(
                {cpu},
                [](void* p) {
                    *static_cast<uint64_t*>(p) = preemptions();
                    x86::set_interrupt_handler(0xf4, nullptr);
                    x86::set_interrupt_handler(0xf5, nullptr);
                    x86::set_interrupt_handler(0xf6, nullptr);
                },
                &count) ||
            count < 16) {
            KLOG(error, "xstate", "handoff coverage failed CPU=%u count=%u", uint64_t(cpu), count);
            return false;
        }
        KLOG(debug, "scheduler", "CPU=%u asynchronous handoffs=%u", uint64_t(cpu), count);
    }
    KLOG(
        info, "xstate",
        "CPUs=%u migration=%u non-yielding x87/MMX/SIMD, nested IRQ, TLS and compiled FP tests passed",
        uint64_t(cpus), uint64_t(migrate));
    destinations.reset();
    workers.reset();
    probes.reset();
    images.reset();
    return true;
}
}

#else
namespace kernel::thread {
bool extended_state_self_test(bool) {
    return false;
}
}
#endif
