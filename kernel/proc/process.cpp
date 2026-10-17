#include "internal.hpp"
#include <kernel/spinlock.hpp>
#include <kernel/debug.hpp>
#include <kernel/scheduler_placement.hpp>
#include <new>

namespace kernel::process {

// Kernel process groups currently share one address-space descriptor.
// Membership owns references separately from the caller's owning reference.
struct Process {
    Id identity{};
    const AddressSpace* space = nullptr;
    char label[32]{};
    unsigned references = 1;
    SpinLock lock;
    thread::Thread* threads = nullptr;
    size_t count = 0;
#if TUNIX_SCHED_GROUP_LLC
    sched::CacheGroup<x86::max_cpus> cache{};
#endif
};

namespace {
constinit AddressSpace kernel_space{AddressSpace::Kind::kernel};
constinit Process kernel_owner{{0}, &kernel_space, "kernel", 1, {}, nullptr, 0};
alignas(Process) uint8_t storage[32][sizeof(Process)];
Process* processes[32];
uint64_t next_id = 2;
SpinLock pool_lock;

bool management_context() {
    const auto& cpu = x86::current_cpu();
    return !cpu.interrupt_depth && !cpu.draining_work && !preempt::depth();
}
}

Process& kernel_process() {
    return kernel_owner;
}

void initialize_kernel_space(uint64_t root) {
    if (!root || kernel_space.root)
        debug::panic("process", "kernel root initialized twice");
    kernel_space.root = root;
}

Id id(const Process& p) {
    return p.identity;
}

const char* name(const Process& p) {
    return p.label;
}

const AddressSpace& address_space(const Process& p) {
    return *p.space;
}

void set_address_space(Process& p, const AddressSpace& space) {
    p.space = &space;
#if TUNIX_SCHED_GROUP_LLC
    p.cache.reset(); // Exec replaces the working set, not service entitlement.
#endif
}

uint64_t preferred_cpus(const Process& p) {
#if TUNIX_SCHED_GROUP_LLC
    return &p == &kernel_owner ? 0 : p.cache.preferred();
#else
    (void)p;
    return 0;
#endif
}

void observe_execution(Process& p, unsigned cpu, uint64_t now, uint64_t elapsed) {
#if TUNIX_SCHED_GROUP_LLC
    if (&p != &kernel_owner && __atomic_load_n(&p.count, __ATOMIC_RELAXED) > 1)
        p.cache.observe(cpu, now, elapsed, [](unsigned i) { return x86::topology::get(i).llc; });
#else
    (void)p;
    (void)cpu;
    (void)now;
    (void)elapsed;
#endif
}

size_t thread_count(Process& p) {
    LockedIrq guard(p.lock);
    return p.count;
}

// Slot reuse is allowed only after destroy clears the old identity. IDs
// keep increasing so a reused slot never reuses a previous process identity.
Process* create_kernel(const char* name) {
    x86::IrqGuard guard;
    if (!management_context() || !name)
        return nullptr;
    LockedIrq pool(pool_lock);
    for (size_t i = 0; i < 32; ++i) {
        if (processes[i] && processes[i]->identity.value)
            continue;
        if (!next_id)
            debug::panic("process", "PID exhaustion");
        auto* p = new (storage[i]) Process;
        processes[i] = p;
        p->identity = {next_id++};
        p->space = &kernel_space;
        for (size_t c = 0; c < sizeof(p->label) - 1 && name[c]; ++c)
            p->label[c] = name[c];
        return p;
    }
    return nullptr;
}

void retain(Process& p) {
    auto n = __atomic_load_n(&p.references, __ATOMIC_RELAXED);
    do {
        if (!n || n == UINT32_MAX)
            debug::panic("process", "invalid retain");
    } while (!__atomic_compare_exchange_n(&p.references, &n, n + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
}

void release(Process& p) {
    auto n = __atomic_load_n(&p.references, __ATOMIC_RELAXED);
    do {
        if (n <= 1)
            debug::panic("process", "owning reference requires destroy");
    } while (!__atomic_compare_exchange_n(&p.references, &n, n - 1, false, __ATOMIC_RELEASE,
                                          __ATOMIC_RELAXED));
}

// Consume the sole owning reference before making the slot reusable. Each
// attached thread owns a reference, so a live membership prevents destruction.
bool destroy(Process& p) {
    x86::IrqGuard guard;
    if (&p == &kernel_owner || !management_context())
        return false;
    LockedIrq pool(pool_lock);
    unsigned sole = 1;
    if (!__atomic_compare_exchange_n(&p.references, &sole, 0u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED))
        return false;
    if (p.count)
        debug::panic("process", "unreferenced membership");
    p.identity = {}; // No observers remain; slot may now be reused.
    return true;
}

// Acquire process lifetime before publishing a thread in the membership
// list; detach performs the inverse after unlinking under the same lock.
void attach(Process& p, thread::Thread& t) {
    retain(p);
    LockedIrq guard(p.lock);
    t.process = &p;
    t.process_next = p.threads;
    p.threads = &t;
    __atomic_add_fetch(&p.count, size_t(1), __ATOMIC_RELAXED);
}

void detach(Process& p, thread::Thread& t) {
    {
        LockedIrq guard(p.lock);
        auto** link = &p.threads;
        while (*link && *link != &t)
            link = &(*link)->process_next;
        if (!*link)
            debug::panic("process", "missing thread membership");
        *link = t.process_next;
        __atomic_sub_fetch(&p.count, size_t(1), __ATOMIC_RELAXED);
        t.process = nullptr;
        t.process_next = nullptr;
    }
    release(p);
}
}
