// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <new>

namespace kernel::user {
struct Workload {
    Workload* parent = nullptr;
    uint64_t identity = UINT64_MAX;
    uint32_t uid = UINT32_MAX, role = 0;
    uint32_t weight = 0;
    bool fixed_job = false; ///< Worker job policy survives POSIX process-group changes.
    tunix_workload_kind kind = TU_WORKLOAD_SYSTEM;
    unsigned references = 1;
    ObjectNode uid_node;
    SpinLock lock;
    ObjectIndex members;
    account::Usage departed;
    uint64_t revision = 1;
};

namespace workload {
namespace {
struct DynamicWorkload : Workload {
    task_resource::Ticket charge;
};

constinit Workload boot;
SpinLock users_lock;
ObjectIndex users;

void require(bool condition) {
    if (!condition)
        debug::panic("workload", "membership or accounting invariant");
}

#if TUNIX_SCHED_WORKLOAD_GROUPS
void publish_path(Process& process, Workload& leaf) {
    sched::WorkloadPath path;
    unsigned depth = 0;
    for (auto* group = &leaf; group->parent; group = group->parent)
        ++depth;
    require(depth <= sched::WorkloadPath::levels);
    for (auto* group = &leaf; depth; group = group->parent) {
        path.ids[--depth] = group->identity;
        path.weights[depth] = group->weight;
    }
    process::set_workload_path(*process.kernel_owner, path);
}
#endif

void revise(Workload& group) {
    require(group.revision != UINT64_MAX);
    ++group.revision;
}

account::Usage since(const account::Usage& total, const account::Usage& start) {
    if (total.overflow || start.overflow || total.user < start.user || total.kernel < start.kernel)
        return {0, 0, true};
    return {total.user - start.user, total.kernel - start.kernel};
}

void detach(Process& process, const account::Usage& total) {
    auto& group = *process.workload_group;
    LockedIrq guard(group.lock);
    require(group.members.remove(process.workload_node));
    group.departed.add(since(total, process.workload_start));
    revise(group);
}

Workload* user_root(uint32_t uid) {
    {
        LockedIrq guard(users_lock);
        if (auto* node = users.find(uid)) {
            auto* group = static_cast<Workload*>(node->object);
            retain(*group);
            return group;
        }
    }
    auto* candidate = create(TU_WORKLOAD_USER, boot, uid);
    Workload* result = candidate;
    {
        LockedIrq guard(users_lock);
        if (auto* node = users.find(uid)) {
            result = static_cast<Workload*>(node->object);
            retain(*result);
        } else if (candidate) {
            require(users.insert(candidate->uid_node, uid, candidate));
        }
    }
    if (result != candidate)
        put(candidate);
    return result;
}

long sample(Process& caller, uintptr_t address) {
    struct tunix_workload_sample request{};
    if (!copy_from(*caller.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TUNIX_WORKLOAD_VERSION || request.size != sizeof(request) ||
        request.reserved || request.pid < 0 || request.after == UINT64_MAX ||
        (request.after && (!request.process || !request.identity || !request.revision)))
        return -TU_EINVAL;
    // A group aggregate can include siblings even when selected via self.
    if (capability_mode(caller))
        return -TU_EPERM;
    auto* target = lookup(request.pid ? request.pid : caller.pid);
    if (!target)
        return -TU_ESRCH;
    const auto incarnation = target->incarnation;
    // A live job-control edit may be waiting on its terminal. Readers retry
    // without joining that wait or holding a process reference through it.
    if (!target->workload_gate.try_lock()) {
        user::put(*target);
        return -TU_EAGAIN;
    }
    auto* group = target->workload_group;
    retain(*group);
    target->workload_gate.unlock();
    user::put(*target);

    struct Pin {
        Workload* group;

        ~Pin() {
            put(group);
        }
    } pin{group};

    const auto uid = credentials(caller).user.effective;
    if (uid && group->uid != uid)
        return -TU_EPERM;
    if ((request.process && request.process != incarnation) ||
        (request.identity && request.identity != group->identity))
        return -TU_ESTALE;

    // This is a syscall work quantum. The intrusive index admits members
    // against process metadata independently of observation batch size.
    struct Member {
        Process* process;
        account::Usage start;
    } batch[16];

    unsigned count = 0;
    account::Usage total;
    {
        LockedIrq guard(group->lock);
        if (request.after && request.revision != group->revision)
            return -TU_EAGAIN;
        if (!request.after)
            total = group->departed;
        request.revision = group->revision;
        request.members = group->members.count();
        auto* node = group->members.lower_bound(request.after + 1);
        while (node && count < sizeof(batch) / sizeof(batch[0])) {
            auto& process = *static_cast<Process*>(node->object);
            user::retain(process);
            batch[count++] = {&process, process.workload_start};
            request.after = node->key;
            node = group->members.lower_bound(node->key + 1);
        }
        request.more = node != nullptr;
    }
    bool sampled = true;
    for (unsigned i = 0; i < count; ++i) {
        const auto& member = batch[i];
        account::Usage used;
        if (sampled && process::usage_times(*member.process->kernel_owner, used))
            total.add(since(used, member.start));
        else
            sampled = false;
        user::put(*member.process);
    }
    {
        LockedIrq guard(group->lock);
        if (!sampled || request.revision != group->revision)
            return -TU_EAGAIN;
    }
    if (total.overflow)
        return -TU_EOVERFLOW;
    request.process = incarnation;
    request.identity = group->identity;
    request.parent = group->parent ? group->parent->identity : 0;
    request.kind = group->kind;
    request.uid = group->uid;
    request.service_role = group->role;
    request.user_ns = total.user;
    request.kernel_ns = total.kernel;
    return copy_to(*caller.space, address, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}
}

Workload& system() {
    return boot;
}

Workload* create(tunix_workload_kind kind, Workload& parent, uint32_t uid, unsigned role) {
    task_resource::Ticket ticket;
    if (task_resource::reserve(ticket, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(DynamicWorkload)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(DynamicWorkload), alignof(DynamicWorkload));
    if (!storage)
        return nullptr;
    auto* group = new (storage) DynamicWorkload;
    group->identity = ticket.identity();
    group->charge = static_cast<task_resource::Ticket&&>(ticket);
    group->charge.commit();
    group->kind = kind;
    group->uid = uid;
    group->role = role;
    group->parent = &parent;
    retain(parent);
    return group;
}

Workload* login(uint32_t uid) {
    auto* parent = user_root(uid);
    if (!parent)
        return nullptr;
    auto* group = create(TU_WORKLOAD_LOGIN, *parent, uid);
    put(parent);
    return group;
}

static Workload& launch_root(Workload& group) {
    return group.kind == TU_WORKLOAD_JOB ? *group.parent : group;
}

bool creates_job(Workload& group) {
    return !group.fixed_job && launch_root(group).kind != TU_WORKLOAD_SERVICE;
}

Workload* create_job(Workload& group) {
    auto& root = launch_root(group);
    return create(TU_WORKLOAD_JOB, root, root.uid);
}

Workload* create_app(Workload& group, uint32_t uid) {
    auto& root = launch_root(group);
    return create(TU_WORKLOAD_APP, root.kind == TU_WORKLOAD_APP ? *root.parent : root, uid);
}

uint64_t configure(Workload& group, unsigned weight) {
    require((group.kind == TU_WORKLOAD_APP || group.kind == TU_WORKLOAD_JOB) &&
            !group.members.count());
    group.fixed_job = group.kind == TU_WORKLOAD_JOB;
    group.weight = (1024 * weight + 50) / 100;
    return group.identity;
}

bool admits_job(Workload& current, const Workload& job) {
    return job.parent == &launch_root(current);
}

void retain(Workload& group) {
    if (&group != &boot) {
        const auto previous = __atomic_fetch_add(&group.references, 1u, __ATOMIC_RELAXED);
        require(previous && previous != UINT32_MAX);
    }
}

void put(Workload* group) {
    while (group && group != &boot) {
        if (group->kind == TU_WORKLOAD_USER) {
            LockedIrq guard(users_lock);
            if (__atomic_sub_fetch(&group->references, 1u, __ATOMIC_ACQ_REL))
                return;
            if (group->uid_node.object)
                require(users.remove(group->uid_node));
        } else if (__atomic_sub_fetch(&group->references, 1u, __ATOMIC_ACQ_REL)) {
            return;
        }
        require(!group->members.count());
        auto* parent = group->parent;
        auto* storage = static_cast<DynamicWorkload*>(group);
        auto charge = static_cast<task_resource::Ticket&&>(storage->charge);
        charge.retire();
        storage->~DynamicWorkload();
        memory::deallocate(storage);
        group = parent;
    }
}

void start(Process& process) {
    auto& group = *process.workload_group;
    LockedIrq guard(group.lock);
    require(!process.workload_attached);
    process.workload_attached = true;
    require(group.members.insert(process.workload_node, process.incarnation, &process));
    revise(group);
#if TUNIX_SCHED_WORKLOAD_GROUPS
    publish_path(process, group);
#endif
    __atomic_store_n(&process.state, State::live, __ATOMIC_RELEASE);
}

Workload* attach(Process& process, Workload& group, account::Usage total) {
    auto* previous = process.workload_group;
    if (previous == &group)
        return nullptr;
    require(process.workload_attached);
    retain(group);
    detach(process, total);
    process.workload_group = &group;
    {
        LockedIrq guard(group.lock);
        process.workload_start = total;
        require(group.members.insert(process.workload_node, process.incarnation, &process));
        revise(group);
#if TUNIX_SCHED_WORKLOAD_GROUPS
        publish_path(process, group);
#endif
    }
    return previous;
}

void finish(Process& process, const account::Usage& total) {
    require(process.workload_attached);
    detach(process, total);
    process.workload_attached = false;
}

void release(Process& process) {
    // Failed admission never published a member. The reaper detaches a
    // published member before allowing the last process reference to drop.
    require(!process.workload_attached);
    put(process.workload_group);
}

long control(unsigned operation, uintptr_t address) {
    auto& caller = *current_task()->process;
    switch (operation) {
    case TU_WORKLOAD_ENTER_LIMITED:
        return address ? enter_workload_app(caller, address) : -TU_EFAULT;
    case TU_WORKLOAD_RESOURCES:
        return resources(caller, address);
    case TU_WORKLOAD_SAMPLE:
        return sample(caller, address);
    case TU_WORKLOAD_ENTER_APP:
        return address ? -TU_EINVAL : enter_workload_app(caller);
    default:
        return -TU_EINVAL;
    }
}

#if TUNIX_SELF_TESTS
bool allocation_self_test() {
    const auto before = task_resource::statistics();
    auto* first = login(1000);
    auto* second = login(1000);
    auto* separate = login(1001);
    auto* app = first ? create_app(*first, 1000) : nullptr;
    auto* job = app ? create_job(*app) : nullptr;
    const bool valid = first && second && separate && job && first->identity != second->identity &&
                       first->parent == second->parent && first->parent != separate->parent;
    const auto first_user = first ? first->parent->identity : 0;
    put(first);
    put(second);
    put(separate);
    put(app);
    put(job); // The leaf kept the entire ancestry alive.
    auto* reused = login(1000);
    const bool fresh = reused && reused->parent->identity != first_user;
    put(reused);
    const auto after = task_resource::statistics();
    return valid && fresh && after.metadata.bytes == before.metadata.bytes &&
           after.user_metadata == before.user_metadata;
}
#endif
}
}
