// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/terminal_direct.hpp>
#include "user_internal.hpp"
#include "worker.hpp"
#include <kernel/heap.hpp>
#include <kernel/terminal.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/clock.hpp>
#include <new>

namespace kernel::user {
struct Session {
    UserIdentity identity;
    unsigned references = 1;               // Groups and the controlling terminal own references.
    TerminalAuthority* terminal = nullptr; // Weak backlink; cleared before final terminal release.
    uint64_t terminal_session = 0;         // Stable across job changes, retired on detach.
    bool terminal_hung_up = false;
    uint64_t hung_up_terminal = 0;
};

struct Group {
    UserIdentity identity;
    unsigned references = 1; // Membership collective plus enumeration cursors.
    ObjectIndex members;
    Session* session = nullptr;
    Workload* job = nullptr; // Owning identity of a POSIX job, if enrolled.
    bool orphan = true, orphan_queued = false;
    uint64_t checked_epoch = 0;
    Group* orphan_next = nullptr;
};

namespace {
constinit IdentityIndex identities;
SpinLock relationships; // Queue -> relationships -> task metadata; index callbacks only pin.
ObjectIndex processes;
bool process_admission_closed = false; // relationships
uint64_t next_incarnation = 1;
uint64_t relationship_epoch = 1;
Group* orphan_events = nullptr;
void refresh_job_groups(Process&, Group* previous = nullptr);
void drain_orphan_events();

bool empty(const IdRecord& record) {
    return !record.process && !record.task && !record.group && !record.session &&
           !record.terminal_pins;
}

void require(bool value) {
    if (!value)
        debug::panic("identity", "registry invariant");
}

void retain_group(Group& group) {
    __atomic_add_fetch(&group.references, 1u, __ATOMIC_RELAXED);
}

void put_session(Session* session) {
    if (!session || __atomic_sub_fetch(&session->references, 1u, __ATOMIC_ACQ_REL))
        return;
    // An unpublished candidate has no identity. Published sessions reserve their
    // original leader's ID even when only other, leaderless groups remain.
    if (session->identity.number) {
        LockedIrq guard(relationships);
        identities.release_if(session->identity, [&](IdRecord& record) {
            require(record.session == session);
            record.session = nullptr;
            return empty(record);
        });
    }
    session->~Session();
    IndexMemory::deallocate(session);
}

Session* new_session() {
    auto* storage = IndexMemory::allocate(sizeof(Session), alignof(Session));
    return storage ? new (storage) Session : nullptr;
}

void put_group(Group* group) {
    if (group && !__atomic_sub_fetch(&group->references, 1u, __ATOMIC_ACQ_REL)) {
        put_session(group->session);
        workload::put(group->job);
        group->~Group();
        IndexMemory::deallocate(group);
    }
}

Group* new_group() {
    auto* storage = IndexMemory::allocate(sizeof(Group), alignof(Group));
    return storage ? new (storage) Group : nullptr;
}

Group* leave_group(Process& process) {
    auto* group = process.group_owner;
    require(group && group->members.remove(process.group_node));
    process.group_owner = nullptr;
    if (group->members.count())
        return nullptr;
    identities.release_if(group->identity, [&](IdRecord& record) {
        require(record.group == group);
        record.group = nullptr;
        return empty(record);
    });
    return group;
}

bool matches(const Process& child, ChildSelector selector, unsigned options) {
    const auto state = __atomic_load_n(&child.state, __ATOMIC_ACQUIRE);
    if (state == State::building || (state == State::zombie && !(options & TU_WEXITED)))
        return false;
    return selector.type == TU_P_ALL ||
           (selector.type == TU_P_PID ? child.pid == selector.id : child.group == selector.id);
}

Process* selected_child(Process& parent, ChildSelector selector, unsigned options, bool claim,
                        bool& any, ChildReport& report) {
    LockedIrq guard(relationships);
    any = false;
    const bool exact = selector.type == TU_P_PID;
    if (exact) {
        auto* node = parent.children.find(uint32_t(selector.id));
        any = node && matches(*static_cast<Process*>(node->object), selector, options);
    } else if (selector.type == TU_P_ALL && (options & TU_WEXITED)) {
        any = parent.children.count() != 0;
    } else {
        for (auto* node = parent.children.lower_bound(1); node;
             node = parent.children.lower_bound(node->key + 1)) {
            if (matches(*static_cast<Process*>(node->object), selector, options)) {
                any = true;
                break;
            }
        }
    }
    if (!any)
        return nullptr;
    auto* node = exact ? parent.waitable_children.find(uint32_t(selector.id))
                       : parent.waitable_children.lower_bound(1);
    while (node) {
        auto& child = *static_cast<Process*>(node->object);
        if (matches(child, selector, options)) {
            LockedIrq task_guard(child.tasks_lock);
            report.exited = __atomic_load_n(&child.state, __ATOMIC_ACQUIRE) == State::zombie;
            const bool stopped = (options & TU_WUNTRACED) && child.stop_event;
            const bool continued = (options & TU_WCONTINUED) && child.continue_event;
            const bool ready = report.exited ? options & TU_WEXITED : stopped || continued;
            if (!child.wait_claimed && ready) {
                report.status = report.exited ? child.status
                                : stopped     ? (child.stop_signal << 8) | 127
                                              : 0xffff;
                report.job_epoch = child.job_event_epoch;
                if (claim) {
                    child.wait_claimed = true;
                    retain(child);
                }
                return &child;
            }
        }
        if (exact)
            break;
        node = parent.waitable_children.lower_bound(node->key + 1);
    }
    return nullptr;
}
}

// A worker can observe its local process tree without exposing PIDs of
// its supervisor or PID 1 after adoption. Wait/reaping uses the true parent.
static int32_t local_parent(const Process& p) {
    return !p.domain || (p.parent_owner && p.parent_owner->domain == p.domain) ? p.parent : 0;
}

int32_t confinement::parent_id(Process& p) {
    if (!p.domain)
        return __atomic_load_n(&p.parent, __ATOMIC_ACQUIRE);
    LockedIrq guard(relationships);
    return local_parent(p);
}

// Pin one visible process and copy relationship fields under their owner lock.
Process* observed_process(uint64_t after, uint64_t& limit, int32_t pid, tunix_process_info& out,
                          tunix_process_info_v3* extended) {
    const auto* domain = current_task()->process->domain;
    const auto& visible = domain ? domain->processes : processes;
    for (;;) {
        LockedIrq guard(relationships);
        if (!limit || limit >= next_incarnation)
            limit = next_incarnation - 1;
        // Browsers and other supervisors query one child at a time. Resolve
        // its PID once instead of scanning the whole process tree per child.
        // The identity index is global, so require a matching incarnation
        // in the caller's visible tree before inspecting or pinning anything.
        // Publication and removal hold relationships across both indexes.
        uint64_t selected = 0;
        if (pid) {
            identities.visit(uint32_t(pid), [&](IdRecord& id) {
                if (id.process)
                    selected = id.process->incarnation;
            });
            if (selected <= after || selected > limit)
                return nullptr;
        }
        for (unsigned budget = 0; budget < 8; ++budget) {
            auto* node = pid ? visible.find(selected) : visible.lower_bound(after + 1);
            if (!node || node->key > limit)
                return nullptr;
            after = node->key;
            auto& p = *static_cast<Process*>(node->object);
            if (__atomic_load_n(&p.state, __ATOMIC_ACQUIRE) != State::building) {
                retain(p);
                out.pid = p.pid;
                out.ppid = domain ? local_parent(p) : p.parent;
                out.pgid = p.group;
                out.sid = p.session;
                out.incarnation = p.incarnation;
                out.started_ns = p.started_ns;
                out.has_terminal = p.group_owner && p.group_owner->session->terminal != nullptr;
                if (extended) {
                    extended->started_realtime_ns = p.started_realtime_ns;
                    if (p.started_realtime_valid)
                        out.valid |= TU_PROCESS_START_VALID;
                    // User tasks have neutral policy; no nice-changing syscall exists.
                    extended->nice = 0;
                    out.valid |= TU_PROCESS_NICE_VALID;
                }
                if (extended && out.has_terminal) {
                    const auto& terminal = *p.group_owner->session->terminal;
                    extended->terminal_id = terminal.device_id;
                    unsigned i = 0;
                    for (; i + 1 < sizeof(extended->terminal) && terminal.device_name[i]; ++i)
                        extended->terminal[i] = terminal.device_name[i];
                    extended->terminal[i] = 0;
                }
                return &p;
            }
            if (pid)
                return nullptr;
        }
    }
}

void close_process_admission() {
    LockedIrq guard(relationships);
    process_admission_closed = true;
}

bool register_process(Process& process, Process* parent, task_resource::Error* error,
                      Workload* initial_workload) {
    auto result = identities.reserve();
    if (result.error != IdentityIndex::Error::none) {
        if (error)
            *error = result.error == IdentityIndex::Error::memory ? task_resource::Error::memory
                                                                  : task_resource::Error::identity;
        return false;
    }
    const bool fresh_session = !parent || process.domain != parent->domain;
    Group* initial = fresh_session ? new_group() : nullptr;
    if (initial)
        initial->session = new_session();
    if (fresh_session && (!initial || !initial->session)) {
        put_group(initial);
        identities.release(result.identity);
        if (error)
            *error = task_resource::Error::memory;
        return false;
    }
    bool registered = false;
    {
        LockedIrq guard(relationships);
        if (!process_admission_closed && next_incarnation != UINT64_MAX) {
            process.identity = result.identity;
            process.pid = int32_t(result.identity.number);
            process.incarnation = next_incarnation++;
            process.started_ns = clock::now();
            process.started_realtime_valid = clock::realtime(process.started_realtime_ns);
            process.parent_owner = parent;
            if (parent) {
                retain(*parent);
                process.parent = parent->pid;
                require(parent->children.insert(process.child_node, process.pid, &process));
                process.group_owner = parent->group_owner;
            }
            if (initial) {
                initial->identity = result.identity;
                initial->session->identity = result.identity;
                process.group_owner = initial;
            }
            process.group = int32_t(process.group_owner->identity.number);
            process.session = int32_t(process.group_owner->session->identity.number);
            process.workload_group = initial_workload ? initial_workload
                                     : parent         ? parent->workload_group
                                                      : &workload::system();
            workload::retain(*process.workload_group);
            require(process.group_owner->members.insert(process.group_node, process.incarnation,
                                                        &process));
            require(processes.insert(process.global_node, process.incarnation, &process));
            if (process.domain)
                require(process.domain->processes.insert(process.domain_node, process.incarnation,
                                                         &process));
            require(identities.publish(result.identity, {&process, nullptr, initial,
                                                         initial ? initial->session : nullptr}));
            process.registered = registered = true;
        }
    }
    if (!registered) {
        put_group(initial);
        identities.release(result.identity);
        if (error)
            *error = task_resource::Error::identity;
    }
    return registered;
}

account::Usage collected_usage(Process& process) {
    LockedIrq guard(relationships);
    return process.children_usage;
}

bool remove_process(Process& process, Process* collector) {
    Group* group = nullptr;
    bool removed = false;
    {
        LockedIrq guard(relationships);
        if (process.registered && (!collector || process.parent_owner == collector)) {
            if (collector) {
                // A successful wait commits both removal and usage transfer.
                // Automatic collection and failed copyout never enter this path.
                LockedIrq task_guard(process.tasks_lock);
                require(__atomic_load_n(&process.state, __ATOMIC_ACQUIRE) == State::zombie &&
                        process.wait_claimed);
                collector->children_usage.add(process.final_usage);
                collector->children_usage.add(process.children_usage);
            }
            process.registered = false;
            require(processes.remove(process.global_node));
            if (process.domain)
                require(process.domain->processes.remove(process.domain_node));
            if (auto* parent = process.parent_owner) {
                require(parent->children.remove(process.child_node));
                if (process.waitable)
                    require(parent->waitable_children.remove(process.wait_node));
                process.waitable = false;
            }
            auto* previous = process.group_owner;
            group = leave_group(process);
            refresh_job_groups(process, previous);
            identities.release_if(process.identity, [&](IdRecord& record) {
                require(record.process == &process);
                record.process = nullptr;
                return empty(record);
            });
            removed = true;
        }
    }
    drain_orphan_events();
    put_group(group);
    if (removed) {
        if (process.parent_owner)
            process.parent_owner->events.wake_all();
        put(process);
    }
    return removed;
}

Process* lookup(int32_t pid) {
    Process* result = nullptr;
    identities.visit(uint32_t(pid), [&](IdRecord& record) {
        if (record.process &&
            __atomic_load_n(&record.process->state, __ATOMIC_ACQUIRE) != State::building) {
            result = record.process;
            retain(*result);
        }
    });
    return result;
}

Process* lookup_signal_child(Process& caller, int32_t pid) {
    if (pid <= 0 || !confinement::allows(caller, TU_ALLOW_SIGNAL_CHILDREN))
        return nullptr;
    // Match and retain the same child under the relationship lock. A
    // reaped PID cannot retarget the send, even across a domain boundary.
    LockedIrq guard(relationships);
    auto* node = caller.children.find(uint32_t(pid));
    if (!node)
        return nullptr;
    auto& child = *static_cast<Process*>(node->object);
    if (__atomic_load_n(&child.state, __ATOMIC_ACQUIRE) == State::building ||
        !confinement::active(child))
        return nullptr;
    retain(child);
    return &child;
}

Process* lookup_parent(Process& process) {
    LockedIrq guard(relationships);
    auto* parent = process.parent_owner;
    if (parent)
        retain(*parent);
    return parent;
}

void reparent_children(Process& process) {
    auto* init = lookup(1);
    require(init != nullptr && init != &process);
    for (;;) {
        Process* adopted = nullptr;
        {
            LockedIrq guard(relationships);
            auto* node = process.children.lower_bound(1);
            if (!node)
                break;
            auto& child = *static_cast<Process*>(node->object);
            require(process.children.remove(child.child_node));
            require(init->children.insert(child.child_node, child.pid, &child));
            if (child.waitable) {
                require(process.waitable_children.remove(child.wait_node));
                require(init->waitable_children.insert(child.wait_node, child.pid, &child));
            }
            retain(child);
            adopted = &child;
            retain(*init);
            child.parent_owner = init;
            __atomic_store_n(&child.parent, init->pid, __ATOMIC_RELEASE);
            refresh_job_groups(child);
        }
        drain_orphan_events();
        auto_reap(*adopted);
        put(*adopted);
        put(process); // Drop the transferred child's old parent pin outside locks.
    }
    init->events.wake_all();
    put(*init);
}

void refresh_waitable(Process& process) {
    LockedIrq guard(relationships);
    if (!process.registered || !process.parent_owner)
        return;
    LockedIrq task_guard(process.tasks_lock);
    const bool ready = __atomic_load_n(&process.state, __ATOMIC_ACQUIRE) == State::zombie ||
                       process.stop_event || process.continue_event;
    if (ready && !process.waitable)
        require(process.parent_owner->waitable_children.insert(process.wait_node, process.pid,
                                                               &process));
    else if (!ready && process.waitable)
        require(process.parent_owner->waitable_children.remove(process.wait_node));
    process.waitable = ready;
}

Process* claim_child(Process& parent, ChildSelector selector, unsigned options, bool& any,
                     ChildReport& report) {
    return selected_child(parent, selector, options, true, any, report);
}

bool child_ready(Process& parent, ChildSelector selector, unsigned options) {
    bool any;
    ChildReport report;
    return selected_child(parent, selector, options, false, any, report) || !any;
}

long change_group(Process& caller, Process& process, int32_t number) {
    if (!process.workload_gate.lock())
        return -TU_EINTR;

    struct Gate {
        thread::Mutex& mutex;

        ~Gate() {
            mutex.unlock();
        }
    } gate{process.workload_gate};

    account::Usage used;
    const bool move = process.workload_attached && workload::creates_job(*process.workload_group) &&
                      number != __atomic_load_n(&process.group, __ATOMIC_ACQUIRE);
    if (move && !process::usage_times(*process.kernel_owner, used))
        return -TU_EAGAIN;
    auto* candidate = number == process.pid ? new_group() : nullptr;
    if (number == process.pid && !candidate)
        return -TU_ENOMEM;
    if (candidate && move) {
        candidate->job = workload::create_job(*process.workload_group);
        if (!candidate->job) {
            put_group(candidate);
            return -TU_ENOMEM;
        }
    }
    terminal::Transition transition(false);
    terminal::direct::withdraw_process(process);
    Group* retired = nullptr;
    Workload* displaced = nullptr;
    long result = -TU_EPERM;
    {
        LockedIrq guard(relationships);
        Group* group = nullptr;
        identities.visit(uint32_t(number), [&](IdRecord& record) { group = record.group; });
        // All relationship/exec checks and publication share one commit lock.
        // In particular, a child cannot change sessions between validation and join.
        if (!process.registered || (caller.pid != process.pid && process.parent_owner != &caller))
            result = -TU_ESRCH;
        else if (caller.pid != process.pid && process.executed)
            result = -TU_EACCES;
        else if (caller.session != process.session || process.session == process.pid)
            result = -TU_EPERM;
        else if (group && group->session != process.group_owner->session)
            result = -TU_EPERM;
        else if (group || candidate) {
            if (!group) {
                group = candidate;
                candidate = nullptr;
                group->identity = process.identity;
                group->session = process.group_owner->session;
                __atomic_add_fetch(&group->session->references, 1u, __ATOMIC_RELAXED);
                require(identities.visit(process.identity,
                                         [&](IdRecord& record) { record.group = group; }));
            }
            if (group != process.group_owner) {
                auto* previous = process.group_owner;
                retired = leave_group(process);
                process.group_owner = group;
                require(group->members.insert(process.group_node, process.incarnation, &process));
                if (move && group->job &&
                    workload::admits_job(*process.workload_group, *group->job))
                    displaced = workload::attach(process, *group->job, used);
                __atomic_store_n(&process.group, number, __ATOMIC_RELEASE);
                refresh_job_groups(process, previous);
            }
            result = 0;
        }
    }
    usb::seat::revalidate_login(process.pid);
    drain_orphan_events();
    put_group(retired);
    put_group(candidate);
    workload::put(displaced);
    return result;
}

Workload* workload::replace_workload(Process& process, Workload& group, account::Usage used) {
    LockedIrq guard(relationships);
    return attach(process, group, used);
}

long create_session(Process& process) {
    terminal::Transition transition(false);
    terminal::direct::withdraw_process(process);
    auto* group = new_group();
    if (!group)
        return -TU_ENOMEM;
    group->session = new_session();
    if (!group->session) {
        put_group(group);
        return -TU_ENOMEM;
    }
    Group* retired = nullptr;
    long result = -TU_EPERM;
    {
        LockedIrq guard(relationships);
        bool reserved = false;
        identities.visit(process.identity,
                         [&](IdRecord& record) { reserved = record.group || record.session; });
        if (process.registered && !reserved) {
            group->identity = process.identity;
            group->session->identity = process.identity;
            auto* previous = process.group_owner;
            retired = leave_group(process);
            process.group_owner = group;
            require(group->members.insert(process.group_node, process.incarnation, &process));
            require(identities.visit(process.identity, [&](IdRecord& record) {
                record.group = group;
                record.session = group->session;
            }));
            __atomic_store_n(&process.group, process.pid, __ATOMIC_RELEASE);
            __atomic_store_n(&process.session, process.pid, __ATOMIC_RELEASE);
            refresh_job_groups(process, previous);
            result = process.pid;
            group = nullptr; // Membership now owns both objects.
        }
    }
    usb::seat::revalidate_login(process.pid);
    drain_orphan_events();
    put_group(retired);
    put_group(group);
    return result;
}

bool same_session(Process& a, Process& b) {
    LockedIrq guard(relationships);
    return a.registered && b.registered && a.session == b.session;
}

void mark_executed(Process& process) {
    LockedIrq guard(relationships);
    process.executed = true;
}

namespace {
// Foreground ownership reserves the numeric identity independently of membership.
// Empty groups disappear from the membership index, but cannot alias a new PID.
void pin_terminal_group(Group& group) {
    retain_group(group);
    require(identities.visit(group.identity, [](IdRecord& record) {
        require(record.terminal_pins != UINT32_MAX);
        ++record.terminal_pins;
    }));
}

void release_terminal_group(Group* group) {
    if (!group)
        return;
    {
        LockedIrq guard(relationships);
        identities.release_if(group->identity, [](IdRecord& record) {
            require(record.terminal_pins != 0);
            --record.terminal_pins;
            return empty(record);
        });
    }
    put_group(group);
}

void advance_terminal(TerminalAuthority& terminal) {
    require(terminal.generation != UINT64_MAX);
    ++terminal.generation;
}

void group_signal(Group& group, int signo) {
    ProcessCursor cursor(int32_t(group.identity.number));
    while (auto* member = cursor.next()) {
        if (__atomic_load_n(&member->group, __ATOMIC_ACQUIRE) == int32_t(group.identity.number))
            post_signal(*member, signo, {signo, 0, 0, 0, 0});
        put(*member);
    }
}

// Relationship mutations refresh only affected groups, once per mutation.
// Admission reads the cached result, never scans the process or member indexes.
bool compute_orphaned(Group& group) {
    for (auto* node = group.members.lower_bound(1); node;
         node = group.members.lower_bound(node->key + 1)) {
        const auto& member = *static_cast<Process*>(node->object);
        if (__atomic_load_n(&member.state, __ATOMIC_ACQUIRE) != State::live ||
            __atomic_load_n(&member.dying, __ATOMIC_ACQUIRE))
            continue;
        const auto* parent = member.parent_owner;
        if (parent && parent->session == member.session && parent->group != member.group &&
            __atomic_load_n(&parent->state, __ATOMIC_ACQUIRE) == State::live &&
            !__atomic_load_n(&parent->dying, __ATOMIC_ACQUIRE))
            return false;
    }
    return true;
}

void refresh_group(Group* group) {
    if (!group || group->checked_epoch == relationship_epoch)
        return;
    group->checked_epoch = relationship_epoch;
    const bool before = group->orphan;
    group->orphan = compute_orphaned(*group);
    if (before || !group->orphan || group->orphan_queued)
        return;
    bool stopped = false;
    for (auto* node = group->members.lower_bound(1); node;
         node = group->members.lower_bound(node->key + 1)) {
        auto& member = *static_cast<Process*>(node->object);
        stopped |= __atomic_load_n(&member.state, __ATOMIC_ACQUIRE) == State::live &&
                   !__atomic_load_n(&member.dying, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(&member.stopped, __ATOMIC_ACQUIRE);
    }
    if (!stopped)
        return;
    pin_terminal_group(*group);
    group->orphan_queued = true;
    group->orphan_next = orphan_events;
    orphan_events = group;
}

void refresh_job_groups(Process& process, Group* previous) {
    require(relationship_epoch != UINT64_MAX);
    ++relationship_epoch;
    refresh_group(previous);
    refresh_group(process.group_owner);
    for (auto* node = process.children.lower_bound(1); node;
         node = process.children.lower_bound(node->key + 1))
        refresh_group(static_cast<Process*>(node->object)->group_owner);
}

void drain_orphan_events() {
    for (;;) {
        Group* group;
        {
            LockedIrq guard(relationships);
            group = orphan_events;
            if (!group)
                return;
            orphan_events = group->orphan_next;
            group->orphan_next = nullptr;
            group->orphan_queued = false;
        }
        group_signal(*group, TU_SIGHUP);
        group_signal(*group, TU_SIGCONT);
        release_terminal_group(group);
    }
}

bool orphaned(Group& group) {
    return group.orphan;
}

}

void job_lifecycle(Process& process) {
    {
        LockedIrq guard(relationships);
        if (process.registered)
            refresh_job_groups(process);
    }
    drain_orphan_events();
}

bool job_orphaned(Process& process) {
    LockedIrq guard(relationships);
    return !process.group_owner || process.group_owner->orphan;
}

bool terminal_direct_allowed(TerminalAuthority& terminal) {
    auto* task = current_task();
    if (!task)
        return false;
    LockedIrq guard(relationships);
    auto& process = *task->process;
    return !process.group_owner->session->terminal_hung_up && terminal.owner &&
           process.group_owner->session == terminal.owner &&
           process.group_owner == terminal.foreground;
}

bool terminal_hung_up(const TerminalAuthority& terminal) {
    auto* task = current_task();
    if (!task)
        return false;
    LockedIrq guard(relationships);
    const auto& session = *task->process->group_owner->session;
    return session.terminal_hung_up && session.hung_up_terminal == terminal.device_id;
}

long terminal_access(TerminalAuthority& terminal, TerminalAccess access, bool stop_background) {
    auto* task = current_task();
    if (!task)
        return 0;
    auto& process = *task->process;
    // The foreground hot path does not scan groups or take an action mutex.
    {
        LockedIrq guard(relationships);
        if (process.group_owner->session->terminal_hung_up &&
            process.group_owner->session->hung_up_terminal == terminal.device_id)
            return -TU_EIO;
        if (!stop_background || process.group_owner->session != terminal.owner ||
            process.group_owner == terminal.foreground)
            return 0;
    }
    const int signo = access == TerminalAccess::read ? TU_SIGTTIN : TU_SIGTTOU;
    tunix_sigaction disposition{};
    {
        ActionGuard guard(process.actions->lock);
        disposition = process.actions->entries[signo];
    }
    Group* stopped = nullptr;
    {
        LockedIrq guard(relationships);
        if (process.group_owner->session->terminal_hung_up &&
            process.group_owner->session->hung_up_terminal == terminal.device_id)
            return -TU_EIO;
        if (!stop_background || process.group_owner->session != terminal.owner ||
            process.group_owner == terminal.foreground)
            return 0;
        const bool suppressed =
            disposition.handler == 1 ||
            (__atomic_load_n(&task->mask, __ATOMIC_ACQUIRE) & (uint64_t(1) << (signo - 1)));
        if (suppressed)
            return access == TerminalAccess::read ? -TU_EIO : 0;
        if (orphaned(*process.group_owner))
            return -TU_EIO;
        stopped = process.group_owner;
        pin_terminal_group(*stopped);
    }
    task->terminal_retry = true;
    group_signal(*stopped, signo);
    release_terminal_group(stopped);
    return -TU_EINTR;
}

void terminal_signal(TerminalAuthority& terminal, int signo) {
    Group* foreground = nullptr;
    {
        LockedIrq guard(relationships);
        foreground = terminal.foreground;
        if (foreground)
            pin_terminal_group(*foreground);
    }
    if (foreground) {
        group_signal(*foreground, signo);
        release_terminal_group(foreground);
    }
}

long terminal_alias(TerminalAuthority& terminal) {
    auto* task = current_task();
    if (!task)
        return -TU_ENXIO;
    LockedIrq guard(relationships);
    return task->process->group_owner->session == terminal.owner ? 0 : -TU_ENXIO;
}

long terminal_acquire(TerminalAuthority& terminal, bool explicit_request) {
    auto* task = current_task();
    if (!task)
        return explicit_request ? -TU_EPERM : 0;
    auto& process = *task->process;
    // A controlled service never acquires session authority from an inherited
    // descriptor or ordinary diagnostics open. Interactive fork children have no role.
    if (capability_mode(process) || confinement::active(process) ||
        active_service_role(process) != service_image::Role::none)
        return explicit_request ? -TU_EPERM : 0;
    LockedIrq guard(relationships);
    auto& session = *process.group_owner->session;
    if (process.pid != process.session)
        return explicit_request ? -TU_EPERM : 0;
    if (session.terminal == &terminal && terminal.owner == &session)
        return 0;
    if (session.terminal || terminal.owner)
        return explicit_request ? -TU_EPERM : 0;
    // PID, SID and PTY numbers may all be reused. One boot-unique attachment
    // identity scopes account authentication without following foreground jobs.
    static uint64_t next_attachment = 1; // relationships
    if (!next_attachment)
        return -TU_EOVERFLOW;
    session.terminal_session = next_attachment++;
    terminal.owner = &session;
    session.terminal = &terminal;
    session.terminal_hung_up = false;
    session.hung_up_terminal = 0;
    kernel::terminal::retain(kernel::terminal::instance(terminal));
    __atomic_add_fetch(&session.references, 1u, __ATOMIC_RELAXED);
    pin_terminal_group(*process.group_owner);
    terminal.foreground = process.group_owner;
    advance_terminal(terminal);
    return 0;
}

bool physical_login_foreground(Process& process, const tunix_login_identity& login, unsigned& vt,
                               uint64_t& generation) {
    LockedIrq guard(relationships);
    auto* group = process.group_owner;
    auto* session = group ? group->session : nullptr;
    auto* terminal = session ? session->terminal : nullptr;
    if (!terminal || session->terminal_hung_up || terminal->owner != session ||
        terminal->foreground != group || terminal->device_id != login.terminal ||
        !terminal->endpoint || !kernel::terminal::physical(*terminal->endpoint))
        return false;

    // Foreground changes during ordinary shell job control advance generation.
    // Identify the login by its original session leader, then stamp this grant
    // with the *current* generation so a subsequent foreground change retires it.
    bool same_login = false;
    identities.visit(session->identity.number, [&](IdRecord& record) {
        same_login = record.process && record.process->incarnation == login.identity &&
                     !__atomic_load_n(&record.process->dying, __ATOMIC_ACQUIRE);
    });
    if (!same_login)
        return false;
    vt = kernel::terminal::console_index(*terminal->endpoint);
    generation = terminal->generation;
    return true;
}

bool account_foreground(Process& process, tunix_account_review& review) {
    LockedIrq guard(relationships);
    auto* group = process.group_owner;
    auto* session = group ? group->session : nullptr;
    auto* terminal = session ? session->terminal : nullptr;
    if (!terminal || session->terminal_hung_up || terminal->owner != session ||
        terminal->foreground != group || !session->terminal_session)
        return false;
    review.session = session->terminal_session;
    review.terminal = terminal->device_id;
    review.foreground = terminal->generation;
    return true;
}

// The caller retains its process and holds terminal transition admission when
// establishing identity. This is descriptive login metadata, not an FD grant.
long login_terminal_snapshot(Process& process, tunix_login_identity& result, bool leader) {
    LockedIrq guard(relationships);
    if (!process.group_owner)
        return -TU_ENOTTY;
    const auto* session = process.group_owner->session;
    if (!session || !session->terminal || session->terminal_hung_up ||
        (leader && session->identity.number != uint32_t(process.pid)))
        return -TU_ENOTTY;
    result.terminal = session->terminal->device_id;
    result.generation = session->terminal->generation;
    return 0;
}

long terminal_observe(TerminalAuthority& terminal, unsigned command) {
    LockedIrq guard(relationships);
    if (!terminal.owner)
        return -TU_ENOTTY;
    if (command == TU_TIOCGSID)
        return terminal.owner->identity.number;
    if (command == TU_TIOCGPGRP)
        return terminal.foreground ? long(terminal.foreground->identity.number) : 0;
    return -TU_ENOTTY;
}

long terminal_control(TerminalAuthority& terminal, unsigned command, int32_t number) {
    auto* task = current_task();
    if (!task)
        return -TU_ENOTTY;
    auto& process = *task->process;
    if (command == TU_TIOCSCTTY)
        return number ? -TU_EINVAL : terminal_acquire(terminal, true);
    const bool change = command == TU_TIOCSPGRP;
    if (change && capability_mode(process))
        return -TU_EPERM;
    // Disposition lookup may sleep. It must precede the relationship lock.
    tunix_sigaction disposition{};
    if (change) {
        ActionGuard guard(process.actions->lock);
        disposition = process.actions->entries[TU_SIGTTOU];
    }
    const bool allow_background =
        disposition.handler == 1 ||
        (__atomic_load_n(&task->mask, __ATOMIC_ACQUIRE) & (uint64_t(1) << (TU_SIGTTOU - 1)));
    Group* retired = nullptr;
    Group* stopped = nullptr;
    long result;
    {
        LockedIrq guard(relationships);
        if (!terminal.owner || process.group_owner->session != terminal.owner)
            return -TU_ENOTTY;
        if (command == TU_TIOCGSID)
            return process.session;
        if (command == TU_TIOCGPGRP)
            return terminal.foreground ? long(terminal.foreground->identity.number) : 0;
        if (!change)
            return -TU_ENOTTY;
        if (number <= 0)
            return -TU_EINVAL;
        if (!allow_background && terminal.foreground != process.group_owner) {
            if (orphaned(*process.group_owner))
                return -TU_EIO;
            stopped = process.group_owner;
            pin_terminal_group(*stopped);
            result = -TU_EINTR;
        } else {
            Group* next = nullptr;
            identities.visit(uint32_t(number), [&](IdRecord& record) { next = record.group; });
            if (!next || next->session != terminal.owner || !next->members.count())
                return -TU_EPERM;
            // Multiple children of an interactive pipeline can issue the
            // same tcsetpgrp. Only a real handoff changes the authorization
            // epoch. Validate the issuer even for an idempotent request.
            if (terminal.foreground == next)
                return 0;
            pin_terminal_group(*next);
            retired = terminal.foreground;
            terminal.foreground = next;
            advance_terminal(terminal);
            result = 0;
        }
    }
    usb::seat::revalidate_login();
    release_terminal_group(retired);
    if (stopped) {
        task->terminal_retry = true;
        group_signal(*stopped, TU_SIGTTOU);
        release_terminal_group(stopped);
    }
    return result;
}

terminal::Instance* pin_terminal_instance() {
    auto* task = current_task();
    if (!task)
        return nullptr;
    LockedIrq guard(relationships);
    auto* authority = task->process->group_owner->session->terminal;
    if (!authority)
        return nullptr;
    auto& endpoint = terminal::instance(*authority);
    terminal::retain(endpoint);
    return &endpoint;
}

void terminal_disconnect(TerminalAuthority& authority) {
    // Revoke all ordinary descriptions before exposing an unowned endpoint.
    // A foreign session's previously opened FD must not reach the next login.
    terminal::retire_description_epoch(terminal::instance(authority));
    Session* released = nullptr;
    Group* foreground = nullptr;
    {
        LockedIrq guard(relationships);
        released = authority.owner;
        if (!released)
            return;
        foreground = authority.foreground;
        authority.owner = nullptr;
        authority.foreground = nullptr;
        released->terminal = nullptr;
        released->terminal_hung_up = true;
        released->hung_up_terminal = authority.device_id;
        advance_terminal(authority);
    }
    usb::seat::revalidate_login();
    // Association pins keep both objects alive until signal delivery completes.
    terminal::hangup(terminal::instance(authority));
    if (foreground) {
        group_signal(*foreground, TU_SIGHUP);
        group_signal(*foreground, TU_SIGCONT);
    }
    release_terminal_group(foreground);
    put_session(released);
    terminal::release(terminal::instance(authority));
}

void terminal_owner_exit(Process& process) {
    terminal::Instance* endpoint;
    {
        LockedIrq guard(relationships);
        auto& session = *process.group_owner->session;
        if (process.pid != process.session || !session.terminal)
            return;
        endpoint = &terminal::instance(*session.terminal);
        terminal::retain(*endpoint);
    }
    {
        terminal::Transition transition(*endpoint);
        bool still_owned;
        {
            LockedIrq guard(relationships);
            still_owned = process.group_owner->session->terminal == &endpoint->authority;
        }
        if (still_owned)
            terminal_disconnect(endpoint->authority);
    }
    terminal::release(*endpoint); // Initial relationship snapshot.
}

ProcessCursor::ProcessCursor(int32_t group, Process* parent, bool include_building)
    : parent_(parent), group_filter_(group != 0), include_building_(include_building) {
    LockedIrq guard(relationships);
    limit_ = next_incarnation - 1;
    if (parent_)
        retain(*parent_);
    if (group_filter_)
        identities.visit(uint32_t(group), [&](IdRecord& record) {
            group_ = record.group;
            if (group_)
                retain_group(*group_);
        });
}

ProcessCursor::~ProcessCursor() {
    put_group(group_);
    if (parent_)
        put(*parent_);
}

Process* ProcessCursor::next() {
    for (;;) {
        LockedIrq guard(relationships);
        if (group_filter_ && !group_)
            return nullptr;
        auto& index = parent_ ? parent_->children : group_ ? group_->members : processes;
        // Bound each lock hold even when many unpublished processes are skipped.
        for (unsigned budget = 0; budget < 8; ++budget) {
            auto* node = index.lower_bound(next_);
            if (!node)
                return nullptr;
            next_ = node->key + 1;
            auto* process = static_cast<Process*>(node->object);
            if (!parent_ && process->incarnation > limit_)
                return nullptr;
            if (process->incarnation <= limit_ &&
                (include_building_ ||
                 __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != State::building)) {
                retain(*process);
                return process;
            }
        }
    }
}

bool register_task(Task& task, task_resource::Error* error) {
    auto& process = *task.process;
    if (!__atomic_load_n(&process.task_count, __ATOMIC_ACQUIRE)) {
        task.identity = process.identity;
        require(identities.visit(process.identity, [&](IdRecord& record) {
            require(!record.task);
            record.task = &task;
        }));
    } else {
        const auto result = identities.reserve();
        if (result.error != IdentityIndex::Error::none) {
            if (error)
                *error = result.error == IdentityIndex::Error::memory
                             ? task_resource::Error::memory
                             : task_resource::Error::identity;
            return false;
        }
        task.identity = result.identity;
        require(identities.publish(task.identity, {nullptr, &task, nullptr}));
    }
    task.tid = int32_t(task.identity.number);
    return true;
}

void unregister_task(Task& task) {
    __atomic_store_n(&task.visible, false, __ATOMIC_RELEASE);
    identities.release_if(task.identity, [&](IdRecord& record) {
        require(record.task == &task);
        record.task = nullptr;
        return empty(record);
    });
    task.identity = {};
}

void rekey_task(Task& task) {
    auto& process = *task.process;
    LockedIrq guard(process.tasks_lock);
    unregister_task(task);
    task.identity = process.identity;
    task.tid = process.pid;
    require(identities.visit(process.identity, [&](IdRecord& record) {
        require(!record.task);
        record.task = &task;
    }));
    __atomic_store_n(&task.visible, true, __ATOMIC_RELEASE);
}

Task* lookup_task(int32_t pid, int32_t tid, uint64_t incarnation) {
    Task* result = nullptr;
    identities.visit(uint32_t(tid), [&](IdRecord& record) {
        auto* task = record.task;
        if (task && task->process->pid == pid &&
            __atomic_load_n(&task->visible, __ATOMIC_ACQUIRE) &&
            (!incarnation || thread::id(*task->thread).value == incarnation) &&
            __atomic_load_n(&task->process->state, __ATOMIC_ACQUIRE) != State::building) {
            auto refs = __atomic_load_n(&task->references, __ATOMIC_RELAXED);
            do {
                require(refs && refs != UINT32_MAX);
            } while (!__atomic_compare_exchange_n(&task->references, &refs, refs + 1, false,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED));
            result = task;
        }
    });
    return result;
}

}
