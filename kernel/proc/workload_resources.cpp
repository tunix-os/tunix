#include "user_internal.hpp"
#include <kernel/resident_page.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <new>

namespace kernel::user::workload {
namespace {
uint64_t controllers;
constexpr unsigned standard_weight = 100, max_weight = 10000;
constexpr uint64_t us_per_period = 100000;
// A dispatch quantum limits stranded bandwidth across CPUs. It does not
// determine the bandwidth entitlement or the number of runnable members.
constexpr uint64_t slice_ns = 1000000;

void require(bool valid) {
    if (!valid)
        debug::panic("workload", "invalid resource accounting");
}

uint64_t counter(const uint64_t& value) {
    return __atomic_load_n(&value, __ATOMIC_RELAXED);
}

bool take(uint64_t& value, uint64_t count, uint64_t limit, uint64_t& denied) {
    auto used = counter(value);
    for (;;) {
        if (count > (limit ? limit : UINT64_MAX) - used) {
            __atomic_add_fetch(&denied, 1, __ATOMIC_RELAXED);
            return false;
        }
        if (__atomic_compare_exchange_n(&value, &used, used + count, true, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return true;
    }
}

void drop(uint64_t& value, uint64_t count) {
    require(__atomic_fetch_sub(&value, count, __ATOMIC_RELAXED) >= count);
}
}

// An optional ledger for a single application subtree. Its identity is
// the existing fair group's immutable identity. Jobs, forks and nested
// isolation domains keep the same ledger as their application root.
struct Controller {
    task_resource::Ticket charge;
    uint64_t references = 1, identity = 0;
    tunix_workload_limits limits{};
    uint64_t tasks = 0, tasks_denied = 0;
    uint64_t throttled_ns = 0, throttles = 0;
    alignas(64) SpinLock cpu_lock;
    uint64_t cpu_ns = 0, period_end = 0, remaining = 0, assigned = 0, debt = 0;
    alignas(64) uint64_t memory = 0, peak = 0, memory_denied = 0, high_events = 0;
    uint64_t compressed = 0, wired = 0, cached = 0, ipc = 0, ipc_denied = 0;
    uint64_t io_read = 0, io_written = 0;
    uint64_t revisit_ns = 0;
    bool queued = false;
    Controller* next = nullptr;
    ResidentSet residents;
};

Controller* current_controller() {
    if (!counter(controllers))
        return nullptr;
    auto* task = current_task();
    return task ? task->process->controller : nullptr;
}

IoScope::IoScope(Controller* owner) {
    if (owner && (task_ = thread::current())) {
        previous_ = task_->io_owner;
        task_->io_owner = owner;
    }
}

IoScope::~IoScope() {
    if (task_)
        task_->io_owner = previous_;
}

Controller* io_owner() {
    if (!counter(controllers))
        return nullptr;
    auto* running = thread::current();
    if (!running)
        return nullptr;
    if (running->io_owner)
        return running->io_owner;
    auto* task = static_cast<Task*>(running->user_data);
    return task ? task->process->controller : nullptr;
}

uint64_t io_identity(Controller* owner) {
    return owner ? owner->identity : 0;
}

unsigned io_weight(Controller* owner) {
    return owner ? owner->limits.io_weight : standard_weight;
}

void submit_io(Controller* owner, bool write, uint64_t bytes) {
    if (owner)
        __atomic_add_fetch(write ? &owner->io_written : &owner->io_read, bytes, __ATOMIC_RELAXED);
}

long read_limits(Process& process, uintptr_t address, tunix_workload_limits& limits) {
    if (!copy_from(*process.space, &limits, address, sizeof(limits)))
        return -TU_EFAULT;
    if (limits.version != TUNIX_WORKLOAD_VERSION || limits.size != sizeof(limits) ||
        limits.cpu_weight > max_weight || limits.io_weight > max_weight ||
        (limits.memory_high && limits.memory_low > limits.memory_high) ||
        (limits.memory_max &&
         (limits.memory_high > limits.memory_max || limits.memory_low > limits.memory_max)))
        return -TU_EINVAL;
    if (!limits.cpu_weight)
        limits.cpu_weight = standard_weight;
    if (!limits.io_weight)
        limits.io_weight = standard_weight;
    if (limits.cpu_quota_us && !limits.cpu_period_us)
        limits.cpu_period_us = us_per_period;
    if (limits.cpu_period_us &&
        (limits.cpu_period_us < 1000 || limits.cpu_period_us > 1000000 ||
         limits.cpu_quota_us < 1000 || limits.cpu_quota_us > UINT64_MAX / 1000))
        return -TU_EINVAL;
    if (!TUNIX_SCHED_WORKLOAD_GROUPS && limits.cpu_weight != standard_weight)
        return -TU_ENOTSUP;
    if ((limits.cpu_weight > standard_weight || limits.io_weight > standard_weight ||
         limits.memory_low) &&
        !may_administer_machine(process))
        return -TU_EPERM;
    return 0;
}

Controller* create_controller(Workload& group, const tunix_workload_limits& limits) {
    task_resource::Ticket ticket;
    if (task_resource::reserve(ticket, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(Controller)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!storage)
        return nullptr;
    auto* result = new (storage) Controller;
    result->identity = configure(group, limits.cpu_weight);
    result->limits = limits;
    result->charge = static_cast<task_resource::Ticket&&>(ticket);
    result->charge.commit();
    __atomic_add_fetch(&controllers, 1, __ATOMIC_RELEASE);
    return result;
}

void retain_controller(Controller* owner) {
    if (owner)
        require(__atomic_fetch_add(&owner->references, 1, __ATOMIC_RELAXED) != UINT64_MAX);
}

namespace {
// Only admission to the pressure FIFO and final retirement touch this shared
// lock. No global queue operations on ordinary faults, forks or unmaps.
SpinLock pressure_lock;
Controller* pending = nullptr;
size_t pending_count = 0;
Controller** tail = &pending;
Controller* retired = nullptr;

void release_many(Controller* owner, size_t count) {
    if (!owner || !count)
        return;
    const auto old = __atomic_fetch_sub(&owner->references, count, __ATOMIC_ACQ_REL);
    require(old >= count);
    if (old != count)
        return;
    require(!owner->tasks && !owner->assigned && !owner->memory && !owner->ipc &&
            !owner->residents.head && !owner->queued);
    // Final release can come from cache or object-index spinlocks. Destruct
    // the metadata ticket and backing later in the normal page daemon.
    LockedIrq guard(pressure_lock);
    owner->next = retired;
    retired = owner;
}
}

void release_controller(Controller* owner) {
    release_many(owner, 1);
}

void drain_retired() {
    Controller* batch;
    {
        LockedIrq guard(pressure_lock);
        batch = retired;
        retired = nullptr;
    }
    while (batch) {
        auto* owner = batch;
        batch = owner->next;
        __atomic_sub_fetch(&controllers, 1, __ATOMIC_RELEASE);
        owner->charge.retire();
        owner->~Controller();
        memory::deallocate(owner);
    }
}

void request_pressure(Controller* owner) {
    if (!owner || __atomic_exchange_n(&owner->queued, true, __ATOMIC_ACQ_REL))
        return;
    retain_controller(owner);
    LockedIrq guard(pressure_lock);
    *tail = owner;
    tail = &owner->next;
    __atomic_add_fetch(&pending_count, 1, __ATOMIC_RELAXED);
}

size_t pending_pressure() {
    return __atomic_load_n(&pending_count, __ATOMIC_RELAXED);
}

Controller* next_pressure() {
    LockedIrq guard(pressure_lock);
    auto* owner = pending;
    if (owner) {
        __atomic_sub_fetch(&pending_count, 1, __ATOMIC_RELAXED);
        pending = owner->next;
        owner->next = nullptr;
        if (!pending)
            tail = &pending;
        __atomic_store_n(&owner->queued, false, __ATOMIC_RELEASE);
    }
    return owner;
}

bool above_high(Controller* owner) {
    if (!owner)
        return false;
    const auto used = counter(owner->memory);
    if (owner->limits.memory_high)
        return used > owner->limits.memory_high;
    // Hard-only budgets need some headroom for the next demand fault.
    return owner->limits.memory_max &&
           used > owner->limits.memory_max - owner->limits.memory_max / 16;
}

bool pressure_due(Controller* owner, uint64_t now) {
    return now >= counter(owner->revisit_ns);
}

void revisit(Controller* owner, uint64_t now, bool progress) {
    if (above_high(owner)) {
        // Recently referenced pages need a second aging pass. A busy or
        // entirely wired set does not warrant a full sweep on every tick.
        __atomic_store_n(&owner->revisit_ns, progress ? now : now + 250000000, __ATOMIC_RELAXED);
        request_pressure(owner);
    }
}

bool below_low(Controller* owner) {
    return owner && owner->limits.memory_low && counter(owner->memory) <= owner->limits.memory_low;
}

bool has_room(Controller* owner, size_t bytes) {
    return !owner || !owner->limits.memory_max ||
           bytes <= owner->limits.memory_max - counter(owner->memory);
}

ResidentSet* resident_set(Controller* owner) {
    return owner && (owner->limits.memory_high || owner->limits.memory_max) ? &owner->residents
                                                                            : nullptr;
}

bool reserve_memory(Controller* owner, size_t bytes, unsigned kind, size_t refs) {
    if (!owner)
        return true;
    if ((kind & ipc) && !take(owner->ipc, bytes, owner->limits.ipc_max, owner->ipc_denied))
        return false;
    if (!take(owner->memory, bytes, owner->limits.memory_max, owner->memory_denied)) {
        if (kind & ipc)
            drop(owner->ipc, bytes);
        request_pressure(owner);
        return false;
    }
    if (refs)
        __atomic_add_fetch(&owner->references, refs, __ATOMIC_RELAXED);
    if (kind & wired)
        wire_memory(owner, bytes);
    if (kind & cached)
        __atomic_add_fetch(&owner->cached, bytes, __ATOMIC_RELAXED);
    const auto used = counter(owner->memory);
    auto peak = counter(owner->peak);
    while (used > peak && !__atomic_compare_exchange_n(&owner->peak, &peak, used, true,
                                                       __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (owner->limits.memory_high && used > owner->limits.memory_high)
        __atomic_add_fetch(&owner->high_events, 1, __ATOMIC_RELAXED);
    if (above_high(owner) && !__atomic_load_n(&owner->queued, __ATOMIC_RELAXED))
        request_pressure(owner);
    return true;
}

void release_memory(Controller* owner, size_t bytes, unsigned kind, size_t refs) {
    if (!owner)
        return;
    if (kind & wired)
        drop(owner->wired, bytes);
    if (kind & cached)
        drop(owner->cached, bytes);
    if (kind & ipc)
        drop(owner->ipc, bytes);
    drop(owner->memory, bytes);
    release_many(owner, refs);
}

bool Reservation::acquire(Controller* owner, size_t bytes, unsigned kind) {
    if (bytes_ || !bytes || !reserve_memory(owner, bytes, kind))
        return false;
    owner_ = owner;
    bytes_ = bytes;
    kind_ = kind;
    return true;
}

bool Reservation::resize(size_t bytes) {
    if (!bytes || !bytes_)
        return false;
    if (bytes > bytes_ && !reserve_memory(owner_, bytes - bytes_, kind_, 0))
        return false;
    if (bytes < bytes_)
        release_memory(owner_, bytes_ - bytes, kind_, 0);
    bytes_ = bytes;
    return true;
}

void Reservation::retire() {
    release_memory(owner_, bytes_, kind_);
    owner_ = nullptr;
    bytes_ = 0;
}

void wire_memory(Controller* owner, size_t bytes, bool add) {
    if (!owner)
        return;
    if (add)
        __atomic_add_fetch(&owner->wired, bytes, __ATOMIC_RELAXED);
    else
        drop(owner->wired, bytes);
}

void compressed_memory(Controller* owner, size_t bytes, bool add) {
    if (!owner)
        return;
    if (add)
        __atomic_add_fetch(&owner->compressed, bytes, __ATOMIC_RELAXED);
    else
        drop(owner->compressed, bytes);
}

bool take_task(Controller* owner) {
    return !owner || take(owner->tasks, 1, owner->limits.tasks_max, owner->tasks_denied);
}

void drop_task(Controller* owner) {
    if (owner)
        drop(owner->tasks, 1);
}

namespace {
uint64_t usage(thread::Thread& task, uint64_t now) {
    uint64_t used;
    require(thread::cpu_timer_sample(task, now, used));
    return used;
}

// Charge only time actually running, excluding hard IRQs. A syscall can
// run past its reservation while holding a lock. It pays the difference
// before user reentry, even if repayment spans several periods.
void settle(CpuSlice& slice, Controller& owner, uint64_t now, uint64_t used) {
    const auto elapsed = used - slice.accounted;
    slice.accounted = used;
    __atomic_add_fetch(&owner.cpu_ns, elapsed, __ATOMIC_RELAXED);
    const auto quota = owner.limits.cpu_quota_us * 1000;
    const auto period = owner.limits.cpu_period_us * 1000;
    if (now >= owner.period_end) {
        const uint64_t periods = owner.period_end ? 1 + (now - owner.period_end) / period : 1;
        owner.period_end = owner.period_end ? owner.period_end + periods * period : now + period;
        // Idle periods may pay earlier debt but cannot bank new runtime.
        if (periods - 1 > owner.debt / quota)
            owner.debt = 0;
        else
            owner.debt -= (periods - 1) * quota;
        const auto paid = owner.debt < quota ? owner.debt : quota;
        owner.remaining = quota - paid;
        owner.debt -= paid;
        owner.assigned = 0;
    }
    if (slice.period_end == owner.period_end) {
        owner.assigned -= slice.granted;
        if (slice.granted > elapsed)
            owner.remaining += slice.granted - elapsed;
    }
    if (elapsed > slice.granted) {
        const auto excess = elapsed - slice.granted;
        const auto paid = owner.remaining < excess ? owner.remaining : excess;
        owner.remaining -= paid;
        owner.debt += excess - paid;
    }
    slice.granted = 0;
    slice.expires = UINT64_MAX;
}
}

void bind_cpu(thread::Thread& task, Controller* owner) {
    if (!owner)
        return;
    x86::IrqGuard guard;
    task.bandwidth.accounted = usage(task, clock::now());
    task.bandwidth.owner = owner;
}

void leave_cpu(thread::Thread& task) {
    auto& slice = task.bandwidth;
    auto& owner = *slice.owner;
    const auto now = clock::now();
    const auto used = usage(task, now);
    if (!owner.limits.cpu_quota_us) {
        __atomic_add_fetch(&owner.cpu_ns, used - slice.accounted, __ATOMIC_RELAXED);
        slice.accounted = used;
        return;
    }
    LockedIrq guard(owner.cpu_lock);
    settle(slice, owner, now, used);
}

uint64_t admit_cpu(thread::Thread& task) {
    auto& slice = task.bandwidth;
    auto& owner = *slice.owner;
    if (!owner.limits.cpu_quota_us)
        return 0;
    const auto now = clock::now();
    if (slice.expires != UINT64_MAX && now < slice.expires)
        return 0;
    const auto used = usage(task, now);
    {
        LockedIrq guard(owner.cpu_lock);
        settle(slice, owner, now, used);
        if (!owner.remaining) {
            // A concurrent CPU may be returning unused runtime before
            // replenishment. In that case reconsider at its grant boundary.
            const auto retry = now + slice_ns;
            return owner.assigned && retry < owner.period_end ? retry : owner.period_end;
        }
        const auto available = owner.period_end - now;
        auto grant = available < slice_ns ? available : slice_ns;
        if (grant > owner.remaining)
            grant = owner.remaining;
        owner.remaining -= grant;
        owner.assigned += grant;
        slice.granted = grant;
        slice.period_end = owner.period_end;
        slice.expires = now + grant;
    }
    timer::refresh();
    return 0;
}

void throttle_cpu(thread::Thread& task, uint64_t deadline) {
    auto& owner = *task.bandwidth.owner;
    const auto start = clock::now();
    // Prompt termination remains possible even with a one-second period.
    // The return path rechecks signals and the grant before user reentry.
    InterruptWait registration(task.sleep_queue);
    task.sleep_queue.wait([](void*) { return false; }, nullptr, deadline, true);
    __atomic_add_fetch(&owner.throttles, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&owner.throttled_ns, clock::now() - start, __ATOMIC_RELAXED);
}

long resources(Process& caller, uintptr_t address) {
    struct tunix_workload_resources row{};
    if (!copy_from(*caller.space, &row, address, sizeof(row)))
        return -TU_EFAULT;
    if (row.version != TUNIX_WORKLOAD_VERSION || row.size != sizeof(row) || row.reserved ||
        row.pid < 0)
        return -TU_EINVAL;
    if (capability_mode(caller) || confinement::active(caller))
        return -TU_EPERM;
    auto* target = lookup(row.pid ? row.pid : caller.pid);
    if (!target)
        return -TU_ESRCH;
    const auto uid = credentials(caller).user.effective;
    const bool permitted = !uid || uid == credentials(*target).user.effective;
    const auto incarnation = target->incarnation;
    auto* owner = __atomic_load_n(&target->controller, __ATOMIC_ACQUIRE);
    retain_controller(owner);
    user::put(*target);

    struct Pin {
        Controller* owner;

        ~Pin() {
            release_controller(owner);
        }
    } pin{owner};

    if (!permitted)
        return -TU_EPERM;
    if ((row.process && row.process != incarnation) ||
        (row.identity && (!owner || row.identity != owner->identity)))
        return -TU_ESTALE;
    if (!owner)
        return -TU_ENOENT;
    const auto pid = row.pid;
    row = {};
    row.version = TUNIX_WORKLOAD_VERSION;
    row.size = sizeof(row);
    row.pid = pid;
    row.process = incarnation;
    row.identity = owner->identity;
    row.limits = owner->limits;
    row.tasks = counter(owner->tasks);
    row.tasks_denied = counter(owner->tasks_denied);
    row.cpu_ns = counter(owner->cpu_ns);
    row.memory = counter(owner->memory);
    row.peak = counter(owner->peak);
    row.compressed = counter(owner->compressed);
    row.wired = counter(owner->wired);
    row.cached = counter(owner->cached);
    row.high_events = counter(owner->high_events);
    row.memory_denied = counter(owner->memory_denied);
    row.io_read = counter(owner->io_read);
    row.io_written = counter(owner->io_written);
    row.ipc = counter(owner->ipc);
    row.ipc_denied = counter(owner->ipc_denied);
    row.throttles = counter(owner->throttles);
    row.throttled_ns = counter(owner->throttled_ns);
    return copy_to(*caller.space, address, &row, sizeof(row)) ? 0 : -TU_EFAULT;
}
}
