// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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

// Resource ownership follows the existing application and job levels of
// the fair scheduler. Jobs hold one reference to their enclosing application.
// A backing object pins its immediate owner, even after the last task exits.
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

    // Per-application circular scan. Hold no list lock while examining
    // resident pages. The root sentinel participates as a resident owner.
    Controller* application = nullptr;
    SpinLock jobs_lock;
    Controller *before = this, *after = this, *cursor = this;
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
    // All jobs use the same device flow. Starting more workers cannot
    // multiply the application's weight at a contended block queue.
    if (owner && owner->application)
        owner = owner->application;
    return owner ? owner->identity : 0;
}

unsigned io_weight(Controller* owner) {
    return owner ? owner->limits.io_weight : standard_weight;
}

void submit_io(Controller* owner, bool write, uint64_t bytes) {
    for (; owner; owner = owner->application)
        __atomic_add_fetch(write ? &owner->io_written : &owner->io_read, bytes, __ATOMIC_RELAXED);
}

long read_limits(Process& process, uintptr_t address, tunix_workload_limits& limits,
                 Controller* application) {
    if (application && application->application)
        return -TU_EPERM; // Already in a fixed job. Further descendants inherit it.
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
    if (application && limits.io_weight && limits.io_weight != application->limits.io_weight)
        return -TU_EINVAL;
    if (!limits.io_weight)
        limits.io_weight = application ? application->limits.io_weight : standard_weight;
    if (limits.cpu_quota_us && !limits.cpu_period_us)
        limits.cpu_period_us = us_per_period;
    if (limits.cpu_period_us &&
        (limits.cpu_period_us < 1000 || limits.cpu_period_us > 1000000 ||
         limits.cpu_quota_us < 1000 || limits.cpu_quota_us > UINT64_MAX / 1000))
        return -TU_EINVAL;
    if (!TUNIX_SCHED_WORKLOAD_GROUPS && limits.cpu_weight != standard_weight)
        return -TU_ENOTSUP;
    if ((limits.cpu_weight > standard_weight ||
         (!application && limits.io_weight > standard_weight) || limits.memory_low) &&
        !may_administer_machine(process))
        return -TU_EPERM;
    return 0;
}

Controller* create_controller(Workload& group, const tunix_workload_limits& limits,
                              Controller* application) {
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
    if (application) {
        require(!application->application);
        result->application = application;
        retain_controller(application);
        LockedIrq guard(application->jobs_lock);
        result->before = application->before;
        result->after = application;
        result->before->after = result;
        application->before = result;
    }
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
    if (auto* app = owner->application) {
        LockedIrq guard(app->jobs_lock);
        if (app->cursor == owner)
            app->cursor = owner->after;
        owner->before->after = owner->after;
        owner->after->before = owner->before;
    }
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
        release_controller(owner->application);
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
    for (; owner; owner = owner->application)
        if (owner->limits.memory_low && counter(owner->memory) <= owner->limits.memory_low)
            return true;
    return false;
}

Controller* pressure_scope(Controller* owner, size_t bytes) {
    for (; owner; owner = owner->application)
        if (owner->limits.memory_max && bytes > owner->limits.memory_max - counter(owner->memory))
            return owner;
    return nullptr;
}

bool has_room(Controller* owner, size_t bytes) {
    return !pressure_scope(owner, bytes);
}

ResidentSet* resident_set(Controller* owner) {
    for (auto* group = owner; group; group = group->application)
        if (group->limits.memory_high || group->limits.memory_max)
            return &owner->residents;
    return nullptr;
}

Controller* reclaim_target(Controller* scope) {
    if (!scope->application) {
        // One constant-time turn per job, including the supervisor itself.
        // The list is weak. Final release detaches under this same lock, so
        // a zero count means we raced retirement and must skip that job.
        LockedIrq guard(scope->jobs_lock);
        auto* target = scope->cursor;
        scope->cursor = target->after;
        auto refs = counter(target->references);
        while (refs) {
            require(refs != UINT64_MAX);
            if (__atomic_compare_exchange_n(&target->references, &refs, refs + 1, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                return target;
        }
    }
    retain_controller(scope);
    return scope;
}

namespace {
bool reserve_bytes(Controller& owner, size_t bytes, unsigned kind) {
    if ((kind & ipc) && !take(owner.ipc, bytes, owner.limits.ipc_max, owner.ipc_denied))
        return false;
    if (!take(owner.memory, bytes, owner.limits.memory_max, owner.memory_denied)) {
        if (kind & ipc)
            drop(owner.ipc, bytes);
        request_pressure(&owner);
        return false;
    }
    return true;
}

void release_bytes(Controller& owner, size_t bytes, unsigned kind) {
    if (kind & ipc)
        drop(owner.ipc, bytes);
    drop(owner.memory, bytes);
}
}

bool reserve_memory(Controller* owner, size_t bytes, unsigned kind, size_t refs) {
    if (!owner)
        return true;
    // Admission happens at both levels before any backing, high-water
    // event or lifetime reference can be published. A failed application
    // reservation returns the worker's entire tentative charge.
    if (!reserve_bytes(*owner, bytes, kind))
        return false;
    if (owner->application && !reserve_bytes(*owner->application, bytes, kind)) {
        release_bytes(*owner, bytes, kind);
        return false;
    }
    if (refs)
        __atomic_add_fetch(&owner->references, refs, __ATOMIC_RELAXED);
    for (auto* group = owner; group; group = group->application) {
        if (kind & wired)
            __atomic_add_fetch(&group->wired, bytes, __ATOMIC_RELAXED);
        if (kind & cached)
            __atomic_add_fetch(&group->cached, bytes, __ATOMIC_RELAXED);
        const auto used = counter(group->memory);
        auto peak = counter(group->peak);
        while (used > peak && !__atomic_compare_exchange_n(&group->peak, &peak, used, true,
                                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        if (group->limits.memory_high && used > group->limits.memory_high)
            __atomic_add_fetch(&group->high_events, 1, __ATOMIC_RELAXED);
        if (above_high(group) && !__atomic_load_n(&group->queued, __ATOMIC_RELAXED))
            request_pressure(group);
    }
    return true;
}

void release_memory(Controller* owner, size_t bytes, unsigned kind, size_t refs) {
    for (auto* group = owner; group; group = group->application) {
        if (kind & wired)
            drop(group->wired, bytes);
        if (kind & cached)
            drop(group->cached, bytes);
        release_bytes(*group, bytes, kind);
    }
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
    for (; owner; owner = owner->application) {
        if (add)
            __atomic_add_fetch(&owner->wired, bytes, __ATOMIC_RELAXED);
        else
            drop(owner->wired, bytes);
    }
}

void compressed_memory(Controller* owner, size_t bytes, bool add) {
    for (; owner; owner = owner->application) {
        if (add)
            __atomic_add_fetch(&owner->compressed, bytes, __ATOMIC_RELAXED);
        else
            drop(owner->compressed, bytes);
    }
}

bool take_task(Controller* owner) {
    if (!owner)
        return true;
    if (!take(owner->tasks, 1, owner->limits.tasks_max, owner->tasks_denied))
        return false;
    auto* app = owner->application;
    if (app && !take(app->tasks, 1, app->limits.tasks_max, app->tasks_denied)) {
        drop(owner->tasks, 1);
        return false;
    }
    return true;
}

void drop_task(Controller* owner) {
    for (; owner; owner = owner->application)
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
void settle(Controller& owner, uint64_t now, uint64_t elapsed, uint64_t granted,
            uint64_t period_end) {
    __atomic_add_fetch(&owner.cpu_ns, elapsed, __ATOMIC_RELAXED);
    if (!owner.limits.cpu_quota_us)
        return;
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
    if (period_end == owner.period_end) {
        owner.assigned -= granted;
        if (granted > elapsed)
            owner.remaining += granted - elapsed;
    }
    if (elapsed > granted) {
        const auto excess = elapsed - granted;
        const auto paid = owner.remaining < excess ? owner.remaining : excess;
        owner.remaining -= paid;
        owner.debt += excess - paid;
    }
}

// Always lock application before job. The one common grant ends at the
// earliest period boundary, so a blocked job never strands parent runtime.
// Unlimited accounts only need an atomic execution-time counter.
bool limited(const Controller* group) {
    return group && group->limits.cpu_quota_us;
}

class BandwidthGuard {
    x86::IrqGuard irq_;
    Controller& job_;

public:
    explicit BandwidthGuard(Controller& job) : job_(job) {
        if (limited(job_.application))
            job_.application->cpu_lock.lock();
        if (limited(&job_))
            job_.cpu_lock.lock();
    }

    ~BandwidthGuard() {
        if (limited(&job_))
            job_.cpu_lock.unlock();
        if (limited(job_.application))
            job_.application->cpu_lock.unlock();
    }
};

void reconcile(CpuSlice& slice, uint64_t now, uint64_t used) {
    const auto elapsed = used - slice.accounted;
    slice.accounted = used;
    auto& owner = *slice.owner;
    if (owner.application)
        settle(*owner.application, now, elapsed, slice.granted, slice.application_end);
    settle(owner, now, elapsed, slice.granted, slice.period_end);
    slice.granted = 0;
    slice.expires = UINT64_MAX;
}

void available(Controller* group, uint64_t now, uint64_t& grant, uint64_t& deadline) {
    if (!limited(group))
        return;
    if (!group->remaining) {
        // A competing CPU can return unused runtime before replenishment.
        auto retry = group->period_end;
        if (group->assigned && now + slice_ns < retry)
            retry = now + slice_ns;
        if (retry > deadline)
            deadline = retry;
    }
    if (grant > group->period_end - now)
        grant = group->period_end - now;
    if (grant > group->remaining)
        grant = group->remaining;
}

void assign(Controller* group, uint64_t grant, uint64_t& end) {
    if (limited(group)) {
        group->remaining -= grant;
        group->assigned += grant;
        end = group->period_end;
    }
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
    const auto now = clock::now();
    const auto used = usage(task, now);
    BandwidthGuard guard(*slice.owner);
    reconcile(slice, now, used);
}

uint64_t admit_cpu(thread::Thread& task) {
    auto& slice = task.bandwidth;
    auto* owner = slice.owner;
    if (!limited(owner) && !limited(owner->application))
        return 0;
    const auto now = clock::now();
    if (slice.expires != UINT64_MAX && now < slice.expires)
        return 0;
    const auto used = usage(task, now);
    {
        BandwidthGuard guard(*owner);
        reconcile(slice, now, used);
        uint64_t deadline = 0, grant = slice_ns;
        available(owner->application, now, grant, deadline);
        available(owner, now, grant, deadline);
        if (deadline)
            return deadline;
        assign(owner->application, grant, slice.application_end);
        assign(owner, grant, slice.period_end);
        slice.granted = grant;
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
    const auto elapsed = clock::now() - start;
    for (auto* group = &owner; group; group = group->application) {
        __atomic_add_fetch(&group->throttles, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&group->throttled_ns, elapsed, __ATOMIC_RELAXED);
    }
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
