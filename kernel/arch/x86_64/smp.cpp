// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/smp.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/scratch.hpp>
#include <kernel/apic.hpp>
#include <kernel/acpi.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/process.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/x86_memory.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/debug.hpp>
#include <kernel/format.hpp>
#include <kernel/irq.hpp>
#include <kernel/cpu_policy.hpp>
#include <kernel/x86_features.hpp>

extern "C" [[noreturn]] void x86_cet_start(void (*continuation)(void*), void* argument);

namespace kernel::smp {
namespace {
constexpr uint8_t mailbox_vector =
    0x2f; // Lower priority than device vectors: drains older pending delivery.
uint32_t count = 1;

// One serialized mailbox per destination. The callback and context remain
// valid until that CPU release-publishes completion of the request sequence.
struct alignas(64) Mailbox {
    SpinLock producers;
    Function function = nullptr;
    void* context = nullptr;
    uint32_t request = 0, done = 0;
};

// One outstanding request per pinned sender. Recipients never take a lock;
// fields stay immutable until every target acknowledges invalidation.
struct alignas(64) TlbRequest {
    uintptr_t addresses[32]{};
    size_t length = 0;
    bool full = false;
    x86::CpuBitmap targets_snapshot;
    uint32_t remaining = 0;
    uint64_t transactions = 0, targets = 0;
};

struct CpuState {
    Mailbox mailbox;
    TlbRequest shootdown;
    alignas(64) x86::CpuBitmap senders;
    uintptr_t boot_stack = 0, boot_stack_bottom = 0;
    thread::Thread* worker = nullptr;
    uint32_t worker_steps = 0;
    bool worker_ok = false;
};

// The BSP invalidates translations before the heap or MADT exists. Its record
// never moves. Allocate only the discovered APs before starting any of them.
constinit CpuState bootstrap{};
constinit OwnedArray<CpuState> secondaries{};

CpuState& state(uint32_t cpu) {
    return cpu ? secondaries[cpu - 1] : bootstrap;
}

void invalidate_local(const uintptr_t* addresses, size_t length, bool full) {
    if (full) {
        x86::flush_local_tlb();
    } else
        for (size_t i = 0; i < length; ++i)
            x86::invalidate_page(addresses[i]);
}

void mailbox_interrupt(x86::InterruptFrame&) {
    auto& mailbox = state(x86::current_cpu().id.value).mailbox;
    const auto sequence = __atomic_load_n(&mailbox.request, __ATOMIC_ACQUIRE);
    if (sequence == __atomic_load_n(&mailbox.done, __ATOMIC_RELAXED))
        return;
    mailbox.function(mailbox.context);
    __atomic_store_n(&mailbox.done, sequence, __ATOMIC_RELEASE);
}

// A receiver consumes immutable requests without taking producer locks.
// Clear its acknowledgment only after the local invalidation is complete.
void tlb_interrupt(x86::InterruptFrame&) {
    const auto self = x86::current_cpu().id.value;
    auto& pending = state(self).senders;
    for (size_t w = 0; w < pending.words(); ++w) {
        if (!pending.load(w))
            continue;
        auto senders = pending.drain(w);
        while (senders) {
            auto& request = state(64 * w + __builtin_ctzll(senders)).shootdown;
            senders &= senders - 1;
            invalidate_local(request.addresses, request.length, request.full);
            __atomic_fetch_sub(&request.remaining, 1u, __ATOMIC_ACQ_REL);
        }
    }
}

void install_handlers() {
    x86::current_cpu().handlers[mailbox_vector] = mailbox_interrupt;
    x86::current_cpu().handlers[apic::tlb_vector] = tlb_interrupt;
}

void worker(void*) {
    const auto id = x86::current_cpu().id.value;
    bool ok = true;
    for (unsigned i = 0; i < 4; ++i) {
        thread::yield();
        const auto deadline = clock::now() + 2000000;
        ok &= thread::sleep_until(deadline) && clock::now() >= deadline;
        __atomic_add_fetch(&state(id).worker_steps, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&state(id).worker_ok, ok, __ATOMIC_RELEASE);
}

// Only one AP starts at a time. Publish progress without taking the console
// lock, so even a wedged AP cannot prevent the BSP from reporting its stage.
const char* startup_stage;

void mark_startup(const char* stage) {
    if constexpr (TUNIX_HARDWARE_SURVEY)
        __atomic_store_n(&startup_stage, stage, __ATOMIC_RELEASE);
}

[[noreturn]] void startup_panic(const char* pattern, ...) {
    char message[160];
    size_t used = 0;
    va_list args;
    va_start(args, pattern);
    format::write(pattern, args, [&](char c) {
        if (used == sizeof(message) - 1)
            return false;
        message[used++] = c;
        return true;
    });
    va_end(args);
    message[used] = 0;
    debug::panic("smp", message);
}

[[noreturn]] void secondary_ready(void* pointer) {
    auto* cpu = static_cast<x86::CpuLocal*>(pointer);
    __atomic_store_n(&cpu->online, true, __ATOMIC_RELEASE);
    thread::idle();
}

// Publish online only after CPU-local IRQ, clock, timer, and scheduler state
// is ready. The BSP then admits this CPU to placement and shootdown masks.
extern "C" [[noreturn]] void secondary_main(x86::CpuLocal* cpu) {
    mark_startup("CPU-local state/IDT");
    const auto& local = state(cpu->id.value);
    x86::initialize_secondary_interrupts(*cpu, local.boot_stack_bottom, local.boot_stack);
    mark_startup("PCID");
    x86::initialize_page_attributes();
    x86::initialize_pcid();
    mark_startup("local APIC");
    if (!apic::initialize_local())
        debug::panic("smp", "AP local APIC initialization failed");
    mark_startup("clock calibration");
    if (!clock::initialize_local(mark_startup))
        debug::panic("smp", "AP clock initialization failed");
    mark_startup("timer");
    timer::initialize_local();
    install_handlers();
    mark_startup("scheduler");
    thread::initialize_local();
    mark_startup("CET continuation");
    x86_cet_start(secondary_ready, cpu);
}
}

uint32_t online_count() {
    return __atomic_load_n(&count, __ATOMIC_ACQUIRE);
}

// Allocate each AP's resources before sending INIT/SIPI. Startup is serial
// because the low-memory trampoline parameter block is shared by all APs.
bool initialize() {
    auto& bsp = x86::current_cpu();
    bsp.online = true;
    install_handlers();
    const auto& platform = acpi::platform();
    size_t aps = 0;
    for (size_t i = 0; i < platform.processor_count; ++i) {
        const auto& processor = platform.processors[i];
        if (processor.enabled && processor.apic_id != bsp.apic_id.value)
            ++aps;
    }
    // Dense CpuId and online_count reserve UINT32_MAX for automatic placement.
    if (aps >= UINT32_MAX - 1)
        return false;
    if ((aps && !secondaries.allocate(aps)) || !memory::prepare_heap_pools(aps) ||
        !memory::prepare_scratch_shards(aps) || !memory::prepare_frame_caches(aps) ||
        !thread::prepare_secondary_schedulers(aps) || !process::prepare_ap_accounting(aps) ||
        !x86::prepare_cpu_locals(aps) || !clock::prepare_cpu_floors(aps + 1))
        return false;
    uint32_t expected = 1;
    for (size_t i = 0; expected <= aps && i < platform.processor_count; ++i) {
        const auto& processor = platform.processors[i];
        if (!processor.enabled || processor.apic_id == bsp.apic_id.value)
            continue;
        if (!bsp.x2apic_mode && processor.apic_id > 255)
            return false;
        auto& cpu = x86::cpu_at({expected});
        cpu.id = {expected};
        cpu.apic_id = {processor.apic_id};
        thread::prepare_cpu_shadows(cpu);
        const auto stack = memory::allocate_pages(4, true);
        if (!stack.base)
            return false;
        state(expected).boot_stack_bottom = uintptr_t(stack.base);
        state(expected).boot_stack = state(expected).boot_stack_bottom + stack.count * 4096;
        if (TUNIX_SELF_TESTS) {
            state(expected).worker = thread::create(worker, nullptr, {expected});
            if (!state(expected).worker)
                return false;
        }
        ++expected;
    }

    for (unsigned i = 0; i < expected; ++i)
        if (!state(i).senders.configure(expected) ||
            !state(i).shootdown.targets_snapshot.configure(expected))
            return false;

    if (expected == 1)
        return true;

    const auto temporary_root = x86::prepare_ap_trampoline();
    if (!temporary_root)
        return false;
    auto* parameters = static_cast<volatile uint64_t*>(
        memory::physical_pointer({x86::ap_trampoline_address() + 0xe00}));
    uint64_t root;
    asm volatile("mov %%cr3,%0" : "=r"(root));
    parameters[0] = temporary_root;
    parameters[1] = root;
    parameters[4] = reinterpret_cast<uintptr_t>(secondary_main);

    for (uint32_t i = 1; i < expected; ++i) {
        auto& cpu = x86::cpu_at({i});
        const auto target = cpu.apic_id; // Retain the firmware destination across AP discovery.
        mark_startup("trampoline");
        parameters[2] = state(i).boot_stack - 8;
        parameters[3] = reinterpret_cast<uintptr_t>(&cpu);
        if (!apic::send(target, 0xc500))
            return false; // INIT assert, level trigger.
        clock::delay(10000000);
        if (!apic::send(target, 0x8500))
            return false; // INIT deassert.
        if (!apic::send(target, 0x600 | uint32_t(x86::ap_trampoline_address() >> 12)))
            return false; // SIPI: selected low-memory page.
        clock::delay(200000);
        if (!apic::send(target, 0x600 | uint32_t(x86::ap_trampoline_address() >> 12)))
            return false;
        // Keep the BSP off the shared reference timer while the AP calibrates.
        const auto start = clock::startup_watchdog_ns();
        while (!__atomic_load_n(&cpu.online, __ATOMIC_ACQUIRE) &&
               clock::startup_watchdog_ns() - start < 1000000000)
            x86::pause();
        if (!__atomic_load_n(&cpu.online, __ATOMIC_ACQUIRE)) {
            if constexpr (TUNIX_HARDWARE_SURVEY)
                startup_panic("AP startup timeout CPU=%u APIC-ID=%u stage=%s", uint64_t(i),
                              uint64_t(target.value),
                              __atomic_load_n(&startup_stage, __ATOMIC_ACQUIRE));
            debug::panic("smp", "AP startup timeout");
        }
        __atomic_store_n(&count, i + 1, __ATOMIC_RELEASE);
        KLOG(info, "smp", "CPU=%u APIC-ID=%u backend=%s online", uint64_t(i),
             uint64_t(cpu.apic_id.value), cpu.x2apic_mode ? "x2APIC" : "xAPIC");
        KLOG(debug, "smp", "CPU=%u clock=%s event=%s LAPIC-hz=%u", uint64_t(i),
             cpu.use_tsc ? "TSC" : "reference", cpu.deadline_timer ? "deadline" : "countdown",
             cpu.lapic_hz);
    }

    x86::finish_ap_trampoline(temporary_root);
    return true;
}

// Pin the sender and keep its callback context alive until acknowledgment.
// Enable IF while waiting so reciprocal requests cannot deadlock each other.
static bool mailbox_call(x86::CpuId target, Function function, void* context, Function sender) {
    x86::IrqGuard entry; // Validate CPU-local context before migration can occur.
    if (target.value >= online_count() || !function || x86::current_cpu().interrupt_depth ||
        x86::current_cpu().draining_work || preempt::depth())
        return false;
    preempt::Guard pin; // The RPC enables IF but must keep its caller CPU-affine.
    const auto saved_irq = x86::irq_save();
    if (target.value == x86::current_cpu().id.value) {
        ++x86::current_cpu().interrupt_depth;
        function(context);
        if (preempt::depth() != 1)
            debug::panic("smp", "local callback leaked preemption exclusion");
        --x86::current_cpu().interrupt_depth;
        x86::irq_restore(saved_irq);
        return true;
    }
    // Permit incoming IPIs while waiting on another CPU or another producer.
    x86::enable_interrupts();
    auto& mailbox = state(target.value).mailbox;
    mailbox.producers.lock();
    mailbox.function = function;
    mailbox.context = context;
    const auto sequence = __atomic_load_n(&mailbox.request, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&mailbox.request, sequence, __ATOMIC_RELEASE);
    if (!apic::send(x86::cpu_at(target).apic_id, mailbox_vector))
        debug::panic("smp", "IPI send failed");
    if (sender)
        sender(context);
    const auto limit = clock::reference_now() + 1000000000;
    while (__atomic_load_n(&mailbox.done, __ATOMIC_ACQUIRE) != sequence) {
        if (clock::reference_now() >= limit)
            debug::panic("smp", "call timeout");
        x86::pause();
    }
    mailbox.producers.unlock();
    x86::irq_restore(saved_irq);
    return true;
}

bool call(x86::CpuId target, Function function, void* context) {
    return mailbox_call(target, function, context, nullptr);
}

bool sample_tsc(x86::CpuId target, uint64_t limit, uint64_t& before, uint64_t& remote,
                uint64_t& after) {
    // Measure a cache-line handshake between two awake CPUs. Including idle
    // exit, IPI delivery and mailbox cleanup can swamp the precision budget.
    // A missed handshake still yields a genuine, wider enclosing bracket.
    struct Probe {
        uint64_t timeout, start{}, counter{}, finish{};
        bool ready{}, go{}, sampled{}, tight{};
    } probe{limit * 8};

    before = clock::tsc();
    const bool ok = mailbox_call(
        target,
        [](void* opaque) {
            auto& p = *static_cast<Probe*>(opaque);
            const auto start = clock::tsc();
            __atomic_store_n(&p.ready, true, __ATOMIC_RELEASE);
            while (!__atomic_load_n(&p.go, __ATOMIC_ACQUIRE) && clock::tsc() - start < p.timeout)
                x86::pause();
            p.tight = __atomic_load_n(&p.go, __ATOMIC_ACQUIRE);
            p.counter = clock::tsc();
            __atomic_store_n(&p.sampled, true, __ATOMIC_RELEASE);
        },
        &probe,
        [](void* opaque) {
            auto& p = *static_cast<Probe*>(opaque);
            const auto start = clock::tsc();
            while (!__atomic_load_n(&p.ready, __ATOMIC_ACQUIRE)) {
                if (clock::tsc() - start >= p.timeout)
                    return;
                x86::pause();
            }
            p.start = clock::tsc();
            __atomic_store_n(&p.go, true, __ATOMIC_RELEASE);
            while (!__atomic_load_n(&p.sampled, __ATOMIC_ACQUIRE)) {
                if (clock::tsc() - p.start >= p.timeout)
                    return;
                x86::pause();
            }
            p.finish = clock::tsc();
        });
    after = clock::tsc();
    remote = probe.counter;
    if (ok && probe.tight && probe.finish) {
        before = probe.start;
        after = probe.finish;
    }
    return ok;
}

// The sender owns a request slot until every target acknowledges.
// Published translations cannot be reclaimed before this function completes.
void shootdown(const uintptr_t* addresses, size_t length, bool full, const x86::CpuBitmap* active) {
    if (x86::current_cpu().interrupt_depth || length > 32 || (length && !addresses))
        debug::panic("mm", "invalid shootdown context/request");
    const auto flags = x86::irq_save();
    preempt::disable(); // The sender owns its slot until every receiver finishes.
    const auto self = x86::current_cpu().id.value;
    auto& request = state(self).shootdown;
    if (__atomic_load_n(&request.remaining, __ATOMIC_ACQUIRE))
        debug::panic("mm", "nested shootdown");
    request.length = length;
    request.full = full;
    for (size_t i = 0; i < length; ++i)
        request.addresses[i] = addresses[i];
    invalidate_local(addresses, length, full);
    const auto cpus = online_count();
    const size_t words = (size_t(cpus) + 63) / 64;
    unsigned targets = 0;
    for (size_t w = 0; w < words; ++w) {
        auto bits = x86::cpu_bits(cpus - 64 * w);
        if (active)
            bits &= active->load(w);
        if (w == self / 64)
            bits &= ~(uint64_t(1) << (self % 64));
        request.targets_snapshot.store(w, bits);
        targets += __builtin_popcountll(bits);
    }
    __atomic_store_n(&request.remaining, targets, __ATOMIC_RELAXED);
    __atomic_add_fetch(&request.transactions, uint64_t(1), __ATOMIC_RELAXED);
    __atomic_add_fetch(&request.targets, uint64_t(targets), __ATOMIC_RELAXED);
    if (targets) {
        x86::enable_interrupts(); // Concurrent senders must acknowledge each other.
        for (size_t w = 0; w < words; ++w) {
            auto bits = request.targets_snapshot.load(w);
            while (bits) {
                const uint32_t target = w * 64 + __builtin_ctzll(bits);
                bits &= bits - 1;
                state(target).senders.set(self);
                if (!apic::send(x86::cpu_at({target}).apic_id, apic::tlb_vector))
                    debug::panic("mm", "TLB IPI send failed");
            }
        }
        const auto limit = clock::reference_now() + 1000000000;
        while (__atomic_load_n(&request.remaining, __ATOMIC_ACQUIRE)) {
            if (clock::reference_now() >= limit)
                debug::panic("mm", "TLB shootdown timeout");
            x86::pause();
        }
    }
    x86::disable_interrupts();
    preempt::enable();
    x86::irq_restore(flags);
}

uint64_t shootdown_targets() {
    uint64_t total = 0;
    for (uint32_t i = 0, online = online_count(); i < online; ++i)
        total += __atomic_load_n(&state(i).shootdown.targets, __ATOMIC_RELAXED);
    return total;
}

uint64_t shootdown_count() {
    uint64_t total = 0;
    for (uint32_t i = 0, online = online_count(); i < online; ++i)
        total += __atomic_load_n(&state(i).shootdown.transactions, __ATOMIC_RELAXED);
    return total;
}

bool self_test() {
    const auto cpus = online_count();
    for (uint32_t i = 1; i < cpus; ++i) {
        const auto limit = clock::now() + 200000000;
        x86::enable_interrupts();
        const auto* worker = state(i).worker;
        if (!worker)
            return false; // Production profiles do not create the self-test workers.
        while (!thread::finished(*worker) && clock::now() < limit)
            x86::pause();
        x86::disable_interrupts();
        if (!thread::finished(*worker) || !state(i).worker_ok || state(i).worker_steps != 4 ||
            !thread::reap(*state(i).worker))
            return false;
        uint32_t id = UINT32_MAX;
        if (!call(
                {i}, [](void* p) { *static_cast<uint32_t*>(p) = x86::current_cpu().id.value; },
                &id) ||
            id != i)
            return false;
    }
    if (cpus > 1) {
        auto* owner = process::create_kernel("smp-lifetime");
        if (!owner)
            return false;

        struct Probe {
            process::Process* owner;
            unsigned cpu = 0;
        } remote_thread{owner};

        auto* t = thread::create(*owner,
                                 [](void* p) {
                                     auto& probe = *static_cast<Probe*>(p);
                                     preempt::disable();
                                     preempt::request();
                                     preempt::enable();
                                     if (&thread::owner(*thread::current()) == probe.owner &&
                                         preempt::can_block() &&
                                         thread::sleep_until(clock::now() + 1000000))
                                         probe.cpu = x86::current_cpu().id.value;
                                 },
                                 &remote_thread, {1});
        if (!t)
            return false;
        if (!call({1}, [](void* p) { thread::retain(*static_cast<thread::Thread*>(p)); }, t))
            return false;
        const auto thread_limit = clock::reference_now() + 200000000;
        while (!thread::finished(*t) && clock::reference_now() < thread_limit)
            x86::pause();
        if (!thread::finished(*t) || remote_thread.cpu != 1 || thread::reap(*t) ||
            process::destroy(*owner))
            return false;
        if (!call(
                {1}, [](void* p) { thread::release(*static_cast<thread::Thread*>(p)); }, t) ||
            !thread::reap(*t) || !process::destroy(*owner))
            return false;
        if (!irq::migration_self_test({1}))
            return false;
        // Populate a remote TLB, replace its PTE, and require the new frame.
        const auto a = memory::pages.allocate(), b = memory::pages.allocate();
        if (!a || !b)
            return false;
        *static_cast<uint64_t*>(memory::physical_pointer({a})) = 0x1234;
        *static_cast<uint64_t*>(memory::physical_pointer({b})) = 0x5678;
        constexpr auto va = memory::mapping_base;
        if (!memory::map_page({va}, {a}, memory::Access::read_write))
            return false;
        auto read = [](void* p) {
            *static_cast<uint64_t*>(p) =
                *reinterpret_cast<volatile uint64_t*>(memory::mapping_base);
        };
        uint64_t value = 0;
        if (!call({1}, read, &value) || value != 0x1234 || !memory::unmap_page({va}) ||
            !memory::map_page({va}, {b}, memory::Access::read_write) || !call({1}, read, &value) ||
            value != 0x5678 || !memory::unmap_page({va}) || !memory::pages.release(a) ||
            !memory::pages.release(b))
            return false;
        // Remote timer arm/cancel races expiry; cancellation drains deferred
        // membership on the owner CPU before the caller releases the object.
        unsigned fired = 0;
        timer::Timer timer(
            [](void* p) { __atomic_add_fetch(static_cast<unsigned*>(p), 1u, __ATOMIC_RELAXED); },
            &fired);

        struct Request {
            timer::Timer* timer;
            bool result;
        } request{&timer, false};

        for (unsigned n = 0; n < 16; ++n) {
            if (!call(
                    {1},
                    [](void* p) {
                        auto& r = *static_cast<Request*>(p);
                        r.result = timer::arm(*r.timer, clock::now() + 100000);
                    },
                    &request) ||
                !request.result)
                return false;
            clock::delay(n & 1 ? 200000 : 10000);
            const auto limit = clock::reference_now() + 100000000;
            do {
                if (!call(
                        {1},
                        [](void* p) {
                            auto& r = *static_cast<Request*>(p);
                            r.result = timer::cancel(*r.timer);
                        },
                        &request))
                    return false;
            } while (!request.result && clock::reference_now() < limit);
            if (!request.result)
                return false;
        }
    }
    return true;
}
}
