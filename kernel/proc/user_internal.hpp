// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "seat_offer.hpp"
#include <tunix/scheduling.h>
#include <tunix/confinement.h>
#include <tunix/login.h>
#include <tunix/account_exec.h>
#include "internal.hpp"
#include <kernel/user_memory.hpp>
#include <kernel/userspace.hpp>
#include <tunix/abi.h>
#include <tunix/process_info.h>
#include <kernel/vfs.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/credentials.hpp>
#include <kernel/service_instance.hpp>
#include <kernel/task_index.hpp>
#include <kernel/object_index.hpp>
#include "user_resources.hpp"
#include "workload.hpp"
#include <kernel/terminal_control.hpp>
#include <kernel/clock_references.hpp>
#include <kernel/timer.hpp>
#include <kernel/poll.hpp>

namespace kernel::block {
struct Device;
}

namespace kernel::vfs {
struct BootTable;
}

namespace kernel::storage {
struct Volume;
}

namespace kernel::userfs {
struct Volume;
}

namespace kernel::ipc {
struct PosixQueueNotification;
struct TransportLease;
struct SemaphoreUndo;
}

namespace kernel::user {
namespace confinement {
struct Domain;
}
struct Process;
struct Task;

namespace inheritance {
struct Waiter;
}
struct Group;
struct Session;

struct IdRecord {
    Process* process = nullptr;
    Task* task = nullptr;
    Group* group = nullptr;
    Session* session = nullptr;
    unsigned terminal_pins = 0;
};

using IdentityIndex = IdIndex<IdRecord, IndexMemory>;
using UserIdentity = IdentityIndex::Identity;

struct alignas(64) SignalSave {
    SignalSave* previous = nullptr;
    task_resource::Ticket charge;
    uintptr_t address = 0;
    uintptr_t shadow_ssp = 0;
    x86::InterruptFrame frame{};
    uint64_t mask = 0;

    void* image() {
        return this + 1;
    }

    const void* image() const {
        return this + 1;
    }
};

struct QueuedSignal;

struct SignalQueue {
    QueuedSignal* first = nullptr;
    QueuedSignal* last = nullptr;
};

struct Task {
    task_resource::Ticket charge, shadow_charge;
    ResourceCharge admission;
    Process* process = nullptr;
    thread::Thread* thread = nullptr;
    Task* next = nullptr;
    Task* previous = nullptr;
    UserIdentity identity;
    unsigned references = 1; // Retirement owner plus indexed-lookup leases.
    Task* retire_next = nullptr;
    SpinLock retirement_lock;
    bool reap_waiting = false;
    unsigned reaper_queue = 0; ///< Retirement shard; consumer CPU may change.
    bool visible = false, retiring = false;
    thread::WaitQueue* interrupt_wait = nullptr; // Pinned by InterruptWait registration.
    uint64_t signal_wait_set = 0;                // Protected by Process::tasks_lock.
    bool signal_wait_notified = false; // Predicate for the accepting task's interrupt_wait.
    int32_t tid = 0;
    x86::InterruptFrame initial{};
    uint64_t mask = 0, pending = 0;
    bool suspended_mask = false;
    bool wait_mask = false; ///< Temporary ppoll/pselect mask awaiting return/delivery.
    uint64_t previous_mask = 0;
    tunix_siginfo_v2 info[TU_SIGRTMIN]{};
    SignalQueue realtime[TU_SIGRTMAX - TU_SIGRTMIN + 1]{};
    uintptr_t clear_tid = 0;
    // Linux TASK_COMM_LEN includes the trailing zero. This thread-owned
    // diagnostic label never replaces a trusted image or service identity.
    char linux_comm[16]{};
    uintptr_t robust_head = 0;
    uint64_t robust_owner = 0;
    ObjectIndex priority_locks;                     ///< Owning task, then off-stack retirement.
    inheritance::Waiter* priority_waiter = nullptr; ///< Published for scheduler changes.
    bool robust_skip_pending = false; ///< A committed unlock could not clear the head.
    uintptr_t shadow_base = 0;
    bool terminate = false, exiting = false;
    int exit_status = 0;
    uintptr_t alternate_stack = 0;
    size_t alternate_stack_size = 0;
    uint64_t syscall_number = UINT64_MAX;
    static constexpr unsigned cancel_pending = 1, cancel_active = 2, cancel_async = 4;
    unsigned cancellation = 0;  ///< Atomic request, cancellation point and asynchronous mode.
    uintptr_t cancel_entry = 0; ///< Owning task only, cleared at committed exec.
    bool syscall_cancel_point = false; ///< Preserve the marker across SA_RESTART.
    bool job_parked = false;           // Counted only while stopped at a return-to-userspace gate.
    bool terminal_retry = false;       // Restart terminal control after a default job stop.
    SignalSave* signal_frame = nullptr;
    SignalSave* signal_spare = nullptr; ///< Lazily funded, reused by the next handler.
};

struct Actions {
    unsigned references = 1;
    thread::Mutex lock;   // Process context only; may cover checked copyout.
    SpinLock publication; ///< Brief disposition writes / nonblocking timer observation.
    tunix_sigaction entries[65]{};
};

class ActionGuard {
public:
    explicit ActionGuard(thread::Mutex& lock) : lock_(lock) {
        if (!lock_.lock())
            debug::panic("signal", "disposition lock outside thread context");
    }

    ~ActionGuard() {
        lock_.unlock();
    }

private:
    thread::Mutex& lock_;
};

using Files = vfs::Files;
enum class State { building, live, exiting, zombie };

// Independently owned filesystem state. Native threads share their Process's
// reference; fork copies the state. Keep membership out of task/credential
// objects so future compatibility can choose a different sharing policy.
// Replacement requires the image gate and exactly one actual task; no sibling
// can retain a borrowed context across a process-wide namespace switch.
struct FsContext {
    FsContext() = default;
    FsContext(const FsContext&) = delete;
    FsContext& operator=(const FsContext&) = delete;

    task_resource::Ticket charge;
    unsigned references = 1;
    SpinLock lock; // Snapshot/swap only; release displaced paths after unlocking.
    vfs::Path root, cwd;
    vfs::MountNamespace* mounts = nullptr; // Owning namespace reference.
    unsigned creation_mask = 0022;
};

/** One process-wide ITIMER_REAL, sharing the existing CPU-local deadline tree.
 * Control serializes replacement/copyout. State excludes the bounded callback;
 * no callback takes control or allocates. A bound backend owns a Process pin
 * until tree, deferred and executing ownership have all been cancelled. */
struct RealTimer {
    explicit RealTimer(Process* process) : event(expire, process) {}

    static void expire(void*);
    thread::Mutex control; ///< Syscall replacement/query and final retirement gate.
    SpinLock state;        ///< Short active/deadline/reload exclusion with expiry.
    timer::ProcessTimer event; ///< Intrusive, allocation-free owner-CPU backend.
    uint64_t deadline = 0, interval = 0;
    bool active = false;                    ///< State lock; an expired callback may still be owned.
    bool retained = false, retired = false; ///< Control lock; exit makes retirement permanent.
};

FsContext* create_fs_context();
void retain_fs_context(FsContext&);
/** Thread context, current process only. EBUSY for a linked sibling.
 * Sleep only for already unlinked retirement, before taking topology locks.
 */
long require_context_owner(Process&);
long enter_fs_context(FsContext&);
long mount_control(uintptr_t request);
/// Boot-only leaf for an offline userspace checker. Mount admission checks the signed init role.
long open_boot_check_partition(const storage::Volume&);
/// Read-only candidate lease plus private checker writes. Both calls require signed init.
long open_boot_preview(const block::Device&, unsigned partition);
long read_boot_fstab(const block::Device&, unsigned partition, int preview, const vfs::BootTable&);
long storage_control(uintptr_t request);
void login_peer_snapshot(Process&, tunix_login_peer&);
long login_control(uint64_t operation, uintptr_t request);
bool account_foreground(Process&, tunix_account_review&);
long account_control(x86::InterruptFrame&, uint64_t operation, uintptr_t request);
struct AccountLaunch;
/// Under image_lock, cancel any preparation and release its image and file pins.
void discard_launch(Process&);
bool seat_login_generation(Process&, SeatEpoch&);
long login_terminal_snapshot(Process&, tunix_login_identity&, bool leader);
long namespace_control(uint64_t operation, int fd, unsigned flags, uintptr_t output);
void release_fs_context(FsContext*);

struct Process {
    Process() : real_timer(this) {}

    task_resource::Ticket charge;
    UserAccount* resource_owner = nullptr;
    ResourceLimits resource_limits;
    ResourceCounters resource_usage;
    thread::Mutex fair_controls;  ///< Serializes priority updates and task-list lifetime.
    int fair_nice = 0;            ///< Writes hold fair_controls and authority_lock.
    unsigned default_latency = 0; ///< Protected by authority_lock.
    thread::Mutex workload_gate;  ///< Serializes CPU baselines, group changes and exit.
    workload::Controller* controller = nullptr; ///< Stable until reap, shared by jobs and workers.
    Workload* workload_group = nullptr;         ///< Owning reference through zombie collection.
    ObjectNode workload_node;                   ///< Direct membership under the workload's lock.
    account::Usage workload_start; ///< Lifetime CPU baseline at entry, under workload lock.
    bool workload_attached = false, workload_app_entered = false;
    thread::Mutex cpu_limit_gate;
    CpuTimerClock* cpu_limit_clock = nullptr; ///< Owning reference under cpu_limit_gate.
    unsigned references = 1;                  // Registry plus tasks and temporary lookup pins.
    int32_t pid = 0, parent = 0, group = 0, session = 0;
    UserIdentity identity;
    uint64_t incarnation = 0;
    uint64_t image_epoch = 1;
    userfs::Volume* providers = nullptr;     ///< Weak, protected by the provider registry lock.
    AccountLaunch* account_launch = nullptr; ///< image_lock, never inherited or carried over exec.
    SeatOffer* seat_offer = nullptr; ///< Allocated on first foreground offer, never inherited.
    uint64_t started_ns = 0, started_realtime_ns = 0;
    bool started_realtime_valid = false;
    char observed_name[TU_PROCESS_INFO_NAME] = "userspace"; // image_lock
    char observed_args[TU_PROCESS_INFO_ARGS]{}; // image_lock; no environment disclosure.
    uint32_t observed_args_flags = 0;

    service_instance::Lease service; // Never inherited; serialized by service_lock.
    // Released with the firmware lease FD. Queue claims instead wait for
    // asynchronous CPU retirement during exec_detach.
    bool retained_display_claim{};
    unsigned device_claims = 0;
    bool registered = false, waitable = false;
    Process* parent_owner = nullptr; // Owning pin, changed under relationship lock.
    Group* group_owner = nullptr;
    ObjectNode global_node, child_node, group_node, wait_node;
    confinement::Domain* domain = nullptr; ///< Immutable after registration.
    ObjectNode domain_node;                ///< Private process enumeration by incarnation.
    bool domain_retired = false;
    ObjectIndex children, waitable_children;
    process::Process* kernel_owner = nullptr;
    process::AddressSpace descriptor{process::AddressSpace::Kind::user};
    Space* space = nullptr;
    /// Immutable scheduling ceiling, inherited across fork and retained by exec.
    x86::CpuBitmap allowed_cpus;
    thread::Mutex image_lock;
    SpinLock tasks_lock; // Membership, pending signals, wait status only.
    Task* tasks = nullptr;
    unsigned task_count = 0, live_tasks = 0, parked_tasks = 0;
    Process* finalize_next = nullptr;
    unsigned finalize_queue = 0; ///< Original task-retirement shard, not a CPU binding.
    bool controller_done = false;
    bool shutdown_terminated = false; ///< Written only by PID 1's shutdown sweep.
    State state = State::building;
    bool dying = false, stopped = false, executed = false;
    bool waiting_exec = false; ///< Linux COW vfork, released on exec or final exit.
    int status = 0;
    bool stop_event = false, continue_event = false, stop_reported = false;
    uint64_t job_event_epoch = 0; ///< Distinguishes reports across unlocked copyout.
    int stop_signal = TU_SIGSTOP;
    bool wait_claimed = false;
    // Final self usage is frozen before zombie publication; children usage is
    // serialized by the registry relationship lock and survives exec.
    account::Usage final_usage, children_usage;
    thread::Mutex clock_lock;
    account::ClockReferences clocks;
    uint64_t pending = 0;
    uint64_t coalesced = 0; ///< Ordinary instances independent of prepared notifications.
    tunix_siginfo_v2 info[TU_SIGRTMIN]{};
    SignalQueue queued[TU_SIGRTMAX + 1]{};
    SpinLock callback_lock;
    SignalQueue callbacks; ///< Internal completion queue, independent of application signals.
    thread::WaitQueue callback_ready;
    bool callback_wake = false; ///< Latched control wake when the consumer is between waits.
    Actions* actions = nullptr;
    RealTimer real_timer;
    Files* files = nullptr;
    ipc::TransportLease* transport_leases = nullptr;
    ipc::PosixQueueNotification* queue_notifications = nullptr;
    ipc::SemaphoreUndo* semaphore_undo = nullptr; ///< Process-owned SEM_UNDO memberships.
    thread::Mutex timer_gate;                     ///< Process-local timer ID publication.
    ObjectIndex timers;
    uint64_t next_timer = 1;      ///< Never recycled within this process lifetime.
    thread::Mutex aio_submit;     ///< Serializes admission of a process's request lists.
    ObjectIndex aio_requests;     ///< Control-block identity, retained through aio_return.
    ObjectIndex aio_active_files; ///< Open-description/request identity, until I/O retires.
    thread::WaitQueue aio_drain;  ///< Only the exec owner or last-task reaper may park here.
    size_t aio_active = 0;        ///< Includes completion publication and backing release.
    bool aio_drained = true;      ///< Wait predicate takes no AIO metadata lock.
    uint64_t network_context = 0; // Exact provider incarnation; image_lock changes, no process pin.
    FsContext* filesystem = nullptr; // One owning reference; shared by all threads.
    SpinLock authority_lock;
    security::Credentials credentials;
    tunix_login_identity login{}; // authority_lock; inherited, never changed by exec/setuid.
    bool no_new_privileges = false, secure_exec = false;
    /// UINT64_MAX means no application ceiling. Entry requires exclusive
    /// process state. An active mask is immutable to sibling threads.
    uint64_t ceiling = UINT64_MAX;
    bool capability_mode = false; // Irreversible, inherited by every child.
    uint64_t capabilities = 0;    // Explicit device authority, independent of UID.
    thread::WaitQueue events;
    // A signalfd follows the reader, even across fork. Event sets in a
    // Linux worker have private descriptor tables and detach before exit.
    ipc::PollSource signal_events;
    bool signal_observed = false;
};

namespace confinement {
inline bool active(const Process& process) {
    return __atomic_load_n(&process.ceiling, __ATOMIC_ACQUIRE) != UINT64_MAX;
}

inline bool allows(const Process& process, uint64_t operations) {
    return !(operations & ~__atomic_load_n(&process.ceiling, __ATOMIC_ACQUIRE));
}

bool admit(const Process&, const x86::InterruptFrame&);
long control(unsigned operation, uintptr_t value);
}

// Threads share cwd, while fork takes an independent owning snapshot.
inline vfs::Path current_directory(Process& process) {
    LockedIrq guard(process.filesystem->lock);
    return process.filesystem->cwd;
}

inline void set_directory(Process& process, const vfs::Path& path) {
    vfs::Path replacement(path);
    {
        LockedIrq guard(process.filesystem->lock);
        process.filesystem->cwd.swap(replacement);
    }
}

inline unsigned creation_mask(Process& process) {
    LockedIrq guard(process.filesystem->lock);
    return process.filesystem->creation_mask;
}

inline unsigned exchange_creation_mask(Process& process, unsigned mask) {
    LockedIrq guard(process.filesystem->lock);
    const auto previous = process.filesystem->creation_mask;
    process.filesystem->creation_mask = mask & 0777;
    return previous;
}

/** Publish one stack-owned interruptible queue for the current user task.
 * Destroy before the queue retires; registration is neither nested nor copied.
 * Signal wake holds tasks_lock while using the borrowed pointer, so a queue
 * predicate must not acquire that task lock. Process lifecycle events use the
 * separately woken Process::events queue for predicates that need it.
 * Kernel-only callers are a no-op and receive no user-signal wake guarantee. */
class InterruptWait {
public:
    explicit InterruptWait(thread::WaitQueue& queue);
    ~InterruptWait();
    InterruptWait(const InterruptWait&) = delete;
    InterruptWait& operator=(const InterruptWait&) = delete;

private:
    Task* task_ = nullptr; ///< Kernel-only callers need no userspace wait registration.
};

security::Credentials credentials(Process& process);
long prepare_supplementary_groups(Process&, size_t, uintptr_t, security::Credentials&);
bool capability_mode(Process& process);
long credential_syscall(int operation, uint64_t a, uint64_t b, uint64_t c);
Task* current_task();
Process* lookup(int32_t pid);

// Bounded traversal by stable creation incarnation. Newer processes are excluded;
// concurrent removals/group changes may be skipped. Every result owns a pin.
class ProcessCursor {
public:
    explicit ProcessCursor(int32_t group = 0, Process* parent = nullptr,
                           bool include_building = false);
    ~ProcessCursor();
    Process* next();
    ProcessCursor(const ProcessCursor&) = delete;
    ProcessCursor& operator=(const ProcessCursor&) = delete;

private:
    Group* group_ = nullptr;
    Process* parent_ = nullptr;
    uint64_t next_ = 1, limit_ = 0;
    bool group_filter_ = false;
    bool include_building_ = false;
};

void close_process_admission();
long drain_for_shutdown(bool include_services, int signal);
bool register_process(Process&, Process*, task_resource::Error*, Workload* initial_workload);
bool remove_process(Process&, Process* collector = nullptr);
account::Usage collected_usage(Process&);
Process* lookup_parent(Process&);
/// Return a pinned confined child from this caller's live child index.
/// The caller must check ordinary signal credentials and put the result.
Process* lookup_signal_child(Process& caller, int32_t pid);
void reparent_children(Process&);
void refresh_waitable(Process&);

struct ChildSelector {
    int type;
    int32_t id;
};

struct ChildReport {
    int status = 0;
    uint64_t job_epoch = 0;
    bool exited = false;
};

Process* claim_child(Process&, ChildSelector, unsigned options, bool& any, ChildReport&);
bool child_ready(Process&, ChildSelector, unsigned options);
long change_group(Process& caller, Process& target, int32_t group);
long create_session(Process&);
bool same_session(Process&, Process&);
void mark_executed(Process&);
void job_lifecycle(Process&);
void publish_job_stop(Process&);
bool job_orphaned(Process&);
bool register_task(Task&, task_resource::Error*);
void unregister_task(Task&);
void rekey_task(Task&);
Task* lookup_task(int32_t pid, int32_t tid, uint64_t incarnation = 0);
void put_task(Task&);
void retain(Process& process); // Caller already owns a pin; never revive a raw pointer.
void put(Process& process);
long create_child(x86::InterruptFrame& frame, uint64_t flags, uintptr_t stack, uintptr_t parent_tid,
                  uintptr_t child_tid, uintptr_t tls, uintptr_t scheduling = 0,
                  unsigned handoff = 0, bool suspend_parent = false);
long wait_child(int32_t pid, uintptr_t status, unsigned options, uintptr_t usage = 0);
long wait_child_info(int type, uint32_t id, uintptr_t info, unsigned options, uintptr_t usage = 0);
[[noreturn]] void exit_task(int status, bool group);
void terminate(Process& process, int status);
long process_query(uintptr_t address);
long hardware_query(uintptr_t address);
long system_query(uintptr_t address);
long usage_query(uintptr_t address);
long linux_usage(int who, uintptr_t address);
long linux_times(uintptr_t address);
long linux_child_usage(Process&, bool exited, uintptr_t address);
long cpu_clock(unsigned kind, uint64_t& value);
long clock_reference(uint64_t operation, uintptr_t address);
long thread_schedule(uint64_t operation, uintptr_t argument);
long fair_priority(unsigned operation, unsigned which, uint32_t who, int value);
uint32_t fair_nice_weight(int value);
long decode_schedule(const tunix_sched_param&, thread::Scheduling&);
long thread_affinity(uint64_t operation, uintptr_t address);
long referenced_clock(int32_t id, uint64_t* value);
/// Resolve an in-process clock for a timer. A nonnull result owns a task lease.
long referenced_timer_clock(int32_t id, Task*& task);
Process* observed_process(uint64_t after, uint64_t& limit, int32_t pid, tunix_process_info&,
                          tunix_process_info_v3* = nullptr);
/// Select exactly one source of executable bytes, arguments and authority.
enum class ExecSource { path, descriptor, profile, account };
long execute_image(x86::InterruptFrame& frame, uintptr_t path, uintptr_t argv, uintptr_t envp,
                   ExecSource source = ExecSource::path, cap_profile::Generation* = nullptr);
long generated_code(unsigned operation, uintptr_t address, size_t bytes);
long capability_profile_control(x86::InterruptFrame&, unsigned, uintptr_t);
long service_control(uint64_t operation, uint64_t role, uintptr_t output, uint64_t scope);
/// Boot only, before publishing device workers or service processes.
bool prepare_service_devices(uint64_t epoch, size_t records, service_instance::DeviceCounts counts);

/// Service-policy admission and physical workload funding are independent.
/// Both stay pinned through retirement, including hardware quarantine.
struct DeviceCharge {
    service_instance::Charge service;
    workload::Reservation backing;
};

bool service_device_charge(Process&, uint64_t policy, service_instance::DeviceIdentity,
                           const device::DeviceLimits&, DeviceCharge&,
                           bool reserve_device_only = false);
void service_release_charge(DeviceCharge&);
bool service_display_charge(Process&, uint64_t bytes, DeviceCharge&);
bool service_display_resize(Process&, DeviceCharge&, uint64_t bytes);
/** Ambient authority for machine-wide control or minting grants. Existing FDs have their own ceilings. */
bool may_administer_machine(Process&);
service_image::Role active_service_role(Process&);
service_instance::DeviceIdentity service_device_identity(Process&);
long process_group(int operation, int32_t pid, int32_t group);
void send_child_event(Process& process, int code, int status);
void discard_child_statuses(Process& parent);
void auto_reap(Process&);
long signal_action(int signo, uintptr_t action, uintptr_t previous);
long signal_mask(int how, uintptr_t mask, uintptr_t previous);
long signal_pending(uintptr_t mask);
/// Consume one pending signal from this thread or process. Retire queue storage
/// outside tasks_lock. Signal descriptors never take another task's pending bits.
bool take_pending_signal(uint64_t mask, tunix_siginfo_v2& result);
long signal_accept(uintptr_t mask, uintptr_t info, uintptr_t timeout, size_t info_bytes);
long signal_altstack(uintptr_t sp, uintptr_t replacement, uintptr_t previous);
long signal_suspend(uintptr_t mask, bool pause);
long signal_wait_mask(uintptr_t mask);
void signal_wait_restore(bool interrupted);
long signal_send(int32_t pid, int signo, int32_t tid = 0, uint64_t incarnation = 0);
long thread_signal(uintptr_t target, int signo);
long thread_cancel(uintptr_t target);
long cancel_mode(uintptr_t entry);
void signal_cancel_wait(Task&);
long jump_restore(x86::InterruptFrame& frame, uintptr_t address, int value);
long signal_return(x86::InterruptFrame& frame);
void deliver_signals(x86::InterruptFrame& frame);
bool copy_signal_frames(Task& child, const Task& parent);
void release_signal_frames(Task& task);
void retire_signal_queues(Task&);
void retire_signal_queues(Process&);
long signal_queue(int32_t pid, int signo, uint64_t payload);
/// Allocate delivery storage in process context before publishing a subscription.
QueuedSignal* prepare_signal(Process&, const tunix_siginfo_v2&);
using RecycleSignal = bool (*)(void*, QueuedSignal*, tunix_siginfo_v2* delivered);
void set_signal_recycler(QueuedSignal&, RecycleSignal, void*);
/// Consume the prepared record on every outcome. The caller pins the receiver.
void publish_signal(Process&, QueuedSignal*);
QueuedSignal* prepare_callback(Process&, uint64_t token);
/// Publish a prepaid record without invoking its recycler on refusal.
bool try_publish_callback(Process&, QueuedSignal*, bool deliver);
void publish_callback(Process&, QueuedSignal*, bool deliver = true);
void retire_callbacks(Process&);
long callback_event(uint64_t operation);

inline bool callback_token(uint64_t value) {
    return value && value < TU_CALLBACK_WITHDRAWN;
}

void drop_prepared_signal(QueuedSignal*);
void post_signal(Process& process, int signo, const tunix_siginfo& info, Task* target = nullptr);
void wake_interruptible(Process& process);
bool no_zombie(Process& process);
long futex(uintptr_t address, int operation, uint64_t value, uintptr_t timeout,
           uint32_t mask = UINT32_MAX);
void futex_wake_address(Space& space, uintptr_t address);
void futex_wake_key(const FutexKey&, unsigned count);
bool futex_has_waiters(const FutexKey&);
long robust_register(Task&, uintptr_t head);
long robust_unlock(Task&, uintptr_t entry);
void robust_return(Task&, const x86::InterruptFrame&);
void robust_retire(Task&, Space&);
long priority_mutex(Task&, uint64_t operation, uintptr_t address, uint64_t flags, uint64_t value,
                    uintptr_t timeout);
void retire_priority_mutexes(Task&);
#if TUNIX_PERF_TESTS
bool prepare_futex_statistics(size_t cpus);
#endif
bool futex_statistics(tunix_futex_stats&);
long file_syscall(int operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                  uint64_t f);
long irq_call(int operation, uint64_t a, uint64_t b, uint64_t c);
void release_interrupts(int32_t pid);
long interval_timer(int operation, uint64_t selector, uintptr_t input, uintptr_t output);
void retire_interval_timer(Process&); ///< Reaper/process context, before releasing resources.
long posix_timer(int operation, uint64_t selector, uintptr_t argument, uintptr_t input,
                 uintptr_t output);
void retire_posix_timers(Process&);
long aio_syscall(uint64_t operation, uint64_t a, uint64_t b, uint64_t c);
void retire_aio(Process&);
void post_alarm(Process&); ///< Allocation-free, nonblocking deferred callback path.
}
