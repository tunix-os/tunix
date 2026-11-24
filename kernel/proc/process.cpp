#include "internal.hpp"
#include <kernel/spinlock.hpp>
#include <kernel/debug.hpp>
#include <kernel/scheduler_placement.hpp>
#include <kernel/heap.hpp>
#include <kernel/execution_account.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <new>

namespace kernel::process {

// Kernel process groups currently share one address-space descriptor.
// Membership owns references separately from the caller's owning reference.
struct Process {
    task_resource::Ticket charge;
    Id identity{};
    const AddressSpace* space = nullptr;
    char label[32]{};
    account::Execution execution[x86::max_cpus];
    account::Timeline times[x86::max_cpus];
    user::CpuTimerWatch cpu_timer_clock;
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
alignas(Process) uint8_t kernel_storage[sizeof(Process)];
Process* kernel_owner;
account::Execution cpu_execution[x86::max_cpus];

struct alignas(64) CpuAccounting {
    account::Timeline times;
    Process* owner = nullptr;
    account::Timeline* thread = nullptr;
    bool initialized = false;
};

CpuAccounting cpu_accounting[x86::max_cpus];

bool management_context() {
    const auto& cpu = x86::current_cpu();
    return !cpu.interrupt_depth && !cpu.draining_work && !preempt::depth();
}
}

Process& kernel_process() {
    return *kernel_owner;
}

void initialize_kernel_space(uint64_t root) {
    if (!root || kernel_space.root)
        debug::panic("process", "kernel root initialized twice");
    kernel_space.root = root;
    kernel_owner = new (kernel_storage) Process;
    kernel_owner->space = &kernel_space;
    __builtin_memcpy(kernel_owner->label, "kernel", 7);
}

task_resource::Origin origin(const Process& p) {
    return p.charge.origin();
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

void initialize_accounting(unsigned cpu, uint64_t now) {
    auto& local = cpu_accounting[cpu];
    local.times.change(account::Mode::idle, now);
    local.initialized = true;
}

account::Mode execution_mode(account::Mode next) {
    auto& local = cpu_accounting[x86::current_cpu().id.value];
    if (!local.initialized)
        return account::Mode::inactive;
    const auto now = clock::now();
    const auto previous = local.times.change(next, now);
    if (local.owner) {
        local.owner->times[x86::current_cpu().id.value].change(next, now);
        local.thread->change(next, now);
    }
    return previous;
}

void execution_begin(Process& p, unsigned cpu, uint64_t now, account::Timeline& thread) {
    auto& local = cpu_accounting[cpu];
    local.owner = &p;
    local.thread = &thread;
    local.times.change(account::Mode::kernel, now);
    p.times[cpu].change(account::Mode::kernel, now);
    thread.change(account::Mode::kernel, now);
    p.execution[cpu].begin(now);
    cpu_execution[cpu].begin(now);
    user::observe_cpu_timer(p.cpu_timer_clock, true);
}

void execution_end(Process& p, unsigned cpu, uint64_t now) {
    auto& local = cpu_accounting[cpu];
    local.thread->change(account::Mode::inactive, now);
    p.times[cpu].change(account::Mode::inactive, now);
    local.owner = nullptr;
    local.thread = nullptr;
    local.times.change(account::Mode::idle, now);
    p.execution[cpu].end(now);
    cpu_execution[cpu].end(now);
    user::observe_cpu_timer(p.cpu_timer_clock, false);
}

user::CpuTimerWatch& cpu_timer_watch(Process& process) {
    return process.cpu_timer_clock;
}

bool executing_here(const Process& process) {
    return cpu_accounting[x86::current_cpu().id.value].owner == &process;
}

bool cpu_timer_sample(const Process& process, uint64_t now, uint64_t& used) {
    used = 0;
    const auto count = smp::online_count();
    for (unsigned cpu = 0; cpu < count; ++cpu) {
        account::Times shard;
        if (!process.times[cpu].read(now, shard))
            return false;
        if (UINT64_MAX - used < shard.user || UINT64_MAX - used - shard.user < shard.kernel) {
            used = UINT64_MAX;
            return true;
        }
        used += shard.user + shard.kernel;
    }
    return true;
}

bool cpu_times(unsigned cpu, uint64_t now, account::Times& out) {
    return cpu < x86::max_cpus && cpu_accounting[cpu].times.read(now, out);
}

bool execution_times(const Process& p, uint64_t now, account::Times& out) {
    account::Times total;
    for (const auto& shard : p.times) {
        account::Times value;
        if (!shard.read(now, value))
            return false;
        total.user += value.user;
        total.kernel += value.kernel;
        total.irq += value.irq;
    }
    out = total;
    return true;
}

namespace {
bool sample_usage(const Process& p, account::Usage& out, bool force_rpc) {
    account::Usage total;
    for (unsigned cpu = 0; cpu < x86::max_cpus; ++cpu) {
        struct Sample {
            const account::Timeline* shard;
            account::Times value;
            bool valid = false;
        } sample{&p.times[cpu], {}};

        sample.valid = !(force_rpc && cpu < smp::online_count()) &&
                       sample.shard->read(clock::now(), sample.value);
        if (!sample.valid) {
            // Only this destination can write its shard. The callback runs with
            // IF clear, so a single read must succeed, even under heavy churn.
            // Offline shards never have writers and cannot need this fallback.
            if (!smp::call(
                    x86::CpuId{cpu},
                    [](void* pointer) {
                        auto& s = *static_cast<Sample*>(pointer);
                        s.valid = s.shard->read(clock::now(), s.value);
                    },
                    &sample))
                return false;
            if (!sample.valid)
                debug::panic("account", "owning CPU publication remained unstable");
        }
        total.add({sample.value.user, sample.value.kernel});
    }
    out = total;
    return true;
}

}

bool usage_times(const Process& p, account::Usage& out) {
    return sample_usage(p, out, false);
}

#if TUNIX_SELF_TESTS
bool usage_sampling_self_test(const Process& p) {
    account::Usage before, forced, after;
    return sample_usage(p, before, false) && sample_usage(p, forced, true) &&
           sample_usage(p, after, false) && !before.overflow && !forced.overflow &&
           !after.overflow && forced.user >= before.user && forced.kernel >= before.kernel &&
           after.user >= forced.user && after.kernel >= forced.kernel;
}
#endif

bool cpu_execution_time(unsigned cpu, uint64_t now, uint64_t& total) {
    return cpu < x86::max_cpus && cpu_execution[cpu].read(now, total);
}

bool execution_time(const Process& p, uint64_t now, uint64_t& total) {
    total = 0;
    for (const auto& shard : p.execution) {
        uint64_t value;
        if (!shard.read(now, value))
            return false;
        total += value;
    }
    return true;
}

uint64_t preferred_cpus(const Process& p) {
#if TUNIX_SCHED_GROUP_LLC
    return &p == kernel_owner ? 0 : p.cache.preferred();
#else
    (void)p;
    return 0;
#endif
}

void observe_execution(Process& p, unsigned cpu, uint64_t now, uint64_t elapsed) {
#if TUNIX_SCHED_GROUP_LLC
    if (&p != kernel_owner && __atomic_load_n(&p.count, __ATOMIC_RELAXED) > 1)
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

// Reserve before allocating; unpublished failures return their entire charge.
static Process* prepare(const char* name, task_resource::Error* error, task_resource::Origin origin,
                        bool fail = false) {
    x86::IrqGuard guard;
    if (error)
        *error = task_resource::Error::invalid;
    if (!management_context() || !name)
        return nullptr;
    task_resource::Ticket charge;
    auto failure =
        task_resource::reserve(charge, task_resource::Kind::process, origin, sizeof(Process));
    if (error)
        *error = failure;
    if (failure != task_resource::Error::none)
        return nullptr;
    auto* storage =
        TUNIX_SELF_TESTS && fail ? nullptr : memory::allocate(sizeof(Process), alignof(Process));
    if (!storage) {
        if (error)
            *error = task_resource::Error::memory;
        return nullptr;
    }
    auto* p = new (storage) Process;
    p->identity = {charge.identity()};
    p->charge = static_cast<task_resource::Ticket&&>(charge);
    p->space = &kernel_space;
    for (size_t c = 0; c < sizeof(p->label) - 1 && name[c]; ++c)
        p->label[c] = name[c];
    p->charge.commit();
    return p;
}

Process* create_kernel(const char* name, task_resource::Error* error,
                       task_resource::Origin origin) {
    return prepare(name, error, origin);
}

#if TUNIX_SELF_TESTS
bool allocation_self_test() {
    const auto before = task_resource::statistics();
    task_resource::Error error;
    if (prepare("failure-test", &error, task_resource::Origin::user, true) ||
        error != task_resource::Error::memory)
        return false;
    const auto after = task_resource::statistics();
    return before.bytes == after.bytes && before.processes.count() == after.processes.count() &&
           before.user_bytes == after.user_bytes && before.user_processes == after.user_processes;
}
#endif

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

// Consume the sole owning reference before reclaiming storage. Each
// attached thread owns a reference, so a live membership prevents destruction.
bool destroy(Process& p) {
    x86::IrqGuard guard;
    if (&p == kernel_owner || !management_context())
        return false;
    unsigned sole = 1;
    if (!__atomic_compare_exchange_n(&p.references, &sole, 0u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED))
        return false;
    if (p.count)
        debug::panic("process", "unreferenced membership");
    p.charge.retire();
    auto charge = static_cast<task_resource::Ticket&&>(p.charge);
    p.~Process();
    if (!memory::deallocate(&p))
        debug::panic("process", "object reclamation failed");
    return true;
}

// Acquire process lifetime before publishing a thread in the membership
// list; detach performs the inverse after unlinking under the same lock.
void attach(Process& p, thread::Thread& t) {
    retain(p);
    LockedIrq guard(p.lock);
    t.process = &p;
    t.process_next = p.threads;
    if (p.threads)
        p.threads->process_previous = &t;
    p.threads = &t;
    __atomic_add_fetch(&p.count, size_t(1), __ATOMIC_RELAXED);
}

void detach(Process& p, thread::Thread& t) {
    {
        LockedIrq guard(p.lock);
        if (t.process != &p)
            debug::panic("process", "missing thread membership");
        if (t.process_previous)
            t.process_previous->process_next = t.process_next;
        else
            p.threads = t.process_next;
        if (t.process_next)
            t.process_next->process_previous = t.process_previous;
        t.process_previous = nullptr;
        __atomic_sub_fetch(&p.count, size_t(1), __ATOMIC_RELAXED);
        t.process = nullptr;
        t.process_next = nullptr;
    }
    release(p);
}
}
