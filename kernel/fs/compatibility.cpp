// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compatibility.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/servicefs.hpp>
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/clock.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/compatibility.h>
#include <tunix/service.h>
#include <new>

namespace kernel::compatibility {
namespace {
struct Family;

struct Tree {
    Family* family;
    unsigned kind;
    servicefs::Instance* instance = nullptr;
    ObjectNode ready;
    bool queued = false, attached = false;

    Tree(Family* owner, unsigned index) : family(owner), kind(index) {}
};

struct Family {
    const uint64_t identity;
    unsigned references = 1;
    ObjectNode index, orphan;
    bool closing = false, queued = false;
    Tree trees[2];
    task_resource::Ticket charge;

    explicit Family(uint64_t id) : identity(id), trees{{this, 0}, {this, 1}} {}
};

// Serializes provider ownership and publication families. VFS open
// preparation drops its topology leases before enqueueing service work, so this
// broker may retire attachments without a topology -> broker lock inversion.
thread::Mutex gate;
thread::WaitQueue requests;
uint64_t generation, next_identity = 1;
int32_t owner_pid;
uint64_t owner_incarnation, owner_image;
ObjectIndex views;

// VFS callbacks run without the broker gate. They only queue readiness or
// reclamation hints. The gate owner drops this lock before calling the VFS.
SpinLock event_lock;
ObjectIndex ready, orphans;
unsigned __int128 order;

struct Guard {
    Guard() {
        if (!gate.lock())
            debug::panic("compatibility", "invalid broker context");
    }

    ~Guard() {
        gate.unlock();
    }
};

struct ProviderPin {
    user::Process* process = nullptr;

    ~ProviderPin() {
        if (process)
            user::put(*process);
    }
};

void notify() {
    __atomic_add_fetch(&generation, uint64_t(1), __ATOMIC_RELEASE);
    requests.wake_all();
}

void release(Family& family) {
    if (__atomic_sub_fetch(&family.references, 1u, __ATOMIC_ACQ_REL))
        return;
    family.~Family();
    memory::deallocate(&family);
}

void wake_tree(void* pointer) {
    auto& tree = *static_cast<Tree*>(pointer);
    {
        LockedIrq guard(event_lock);
        if (tree.family->closing || tree.queued)
            return;
        ready.insert(tree.ready, ++order, &tree);
        tree.queued = true;
    }
    notify();
}

void publication(void* pointer, bool attached) {
    auto& tree = *static_cast<Tree*>(pointer);
    {
        LockedIrq guard(event_lock);
        auto& family = *tree.family;
        if (family.closing)
            return;
        tree.attached = attached;
        if (family.trees[0].attached || family.trees[1].attached || family.queued)
            return;
        orphans.insert(family.orphan, family.identity, &family);
        family.queued = true;
    }
    notify();
}

bool owns(user::Process& p) {
    return owner_pid == p.pid && owner_incarnation == p.incarnation &&
           owner_image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
}

void close(Family& family) {
    views.remove(family.index);
    {
        LockedIrq guard(event_lock);
        family.closing = true;
        if (family.queued)
            orphans.remove(family.orphan);
        for (auto& tree : family.trees)
            if (tree.queued)
                ready.remove(tree.ready);
    }
    for (auto& tree : family.trees) {
        if (tree.instance) {
            servicefs::retire(*tree.instance);
            servicefs::release(tree.instance);
        }
    }
    release(family);
}

void close_all() {
    owner_pid = 0;
    owner_incarnation = owner_image = 0;
    while (auto* node = views.lower_bound(0))
        close(*static_cast<Family*>(node->object));
    notify();
}

void prune() {
    for (;;) {
        Family* family = nullptr;
        {
            LockedIrq guard(event_lock);
            auto* node = orphans.lower_bound(0);
            if (!node)
                return;
            family = static_cast<Family*>(node->object);
            orphans.remove(*node);
            family->queued = false;
            if (family->trees[0].attached || family->trees[1].attached)
                continue;
        }
        close(*family);
    }
}

constexpr servicefs::Entry proc[]{{0, 0, "proc"},
                                  {0, TU_COMPAT_CPUINFO, "cpuinfo"},
                                  {0, TU_COMPAT_STAT, "stat"},
                                  {0, TU_COMPAT_UPTIME, "uptime"},
                                  {0, 0, "sys"},
                                  {4, 0, "kernel"},
                                  {5, TU_COMPAT_OSTYPE, "ostype"},
                                  {0, TU_COMPAT_MEMINFO, "meminfo"}};
constexpr servicefs::Entry sys[]{{0, 0, "sys"},
                                 {0, 0, "devices"},
                                 {1, 0, "system"},
                                 {2, 0, "cpu"},
                                 {3, TU_COMPAT_CPU_ONLINE, "online"},
                                 {3, TU_COMPAT_CPU_PRESENT, "present"},
                                 {3, TU_COMPAT_CPU_PRESENT, "possible"}};

bool create(Tree& tree) {
    const auto* manifest = tree.kind ? sys : proc;
    const unsigned count =
        tree.kind ? sizeof(sys) / sizeof(sys[0]) : sizeof(proc) / sizeof(proc[0]);
    tree.instance = servicefs::create(manifest, count, 0x434f4d50 + tree.kind);
    if (!tree.instance)
        return false;
    __atomic_add_fetch(&tree.family->references, 1u, __ATOMIC_RELAXED);
    servicefs::configure(*tree.instance, &tree, wake_tree, publication,
                         [](void* pointer) { release(*static_cast<Tree*>(pointer)->family); });
    return true;
}

Tree* next_ready() {
    LockedIrq guard(event_lock);
    if (auto* node = ready.lower_bound(0)) {
        auto* tree = static_cast<Tree*>(node->object);
        ready.remove(*node);
        tree->queued = false;
        return tree;
    }
    return nullptr;
}
}

bool published_root(const vfs::Path& path) {
    return servicefs::owns_root(path, publication);
}

uint64_t incarnation() {
    Guard guard;
    return owner_incarnation;
}

long populate(int scope, user::FsContext& context, uint64_t& transaction) {
    transaction = 0;
    ProviderPin provider;
    if (scope == TU_CAP_PROFILE_SCOPE) {
        auto& caller = *user::current_task()->process;
        const auto* grant = caller.space->cap_generation;
        Guard guard;
        if (!grant || !(grant->spec.service_flags & TU_CAP_COMPAT_VIEW) ||
            !grant->admits(user::credentials(caller).user.effective) || !owner_incarnation ||
            caller.space->cap_compatibility != owner_incarnation)
            return -TU_EPERM;
        provider.process = user::lookup(owner_pid);
        if (!provider.process || !owns(*provider.process))
            return -TU_ECONNREFUSED;
    } else {
        // A provider directory may survive a credential change or FD transfer.
        // Only root may use that route; other callers need a live image-bound grant.
        if (user::credentials(*user::current_task()->process).user.effective)
            return -TU_EPERM;
        if (auto error = ipc::service_provider(scope, TU_ROLE_COMPATIBILITY, provider.process))
            return error;
    }
    vfs::Path targets[2];
    const char* names[]{"/proc", "/sys"};
    for (unsigned i = 0; i < 2; ++i)
        if (auto error = vfs::namespace_resolve(*context.mounts, context.root, names[i], targets[i],
                                                nullptr, false, false))
            return error;
    Guard guard;
    if (!owns(*provider.process) ||
        user::active_service_role(*provider.process) != service_image::Role::compatibility)
        return -TU_ECONNREFUSED;
    // Nested opt-in replaces only this unpublished private clone's previous
    // compatibility attachments. No source namespace or foreign provider changes.
    for (unsigned i = 0; i < 2; ++i) {
        if (servicefs::owns_root(targets[i], publication)) {
            if (auto error = vfs::namespace_detach(*context.mounts, targets[i]))
                return error;
            targets[i] = {};
            if (auto error = vfs::namespace_resolve(*context.mounts, context.root, names[i],
                                                    targets[i], nullptr, false, false))
                return error;
        }
    }
    prune();
    if (next_identity >= UINT64_MAX / 2)
        return -TU_EOVERFLOW;
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(Family)) != task_resource::Error::none)
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(Family), alignof(Family));
    if (!storage)
        return -TU_ENOMEM;
    auto* family = new (storage) Family(next_identity++);
    family->charge = static_cast<task_resource::Ticket&&>(charge);
    views.insert(family->index, family->identity, family);
    long error = 0;
    for (unsigned i = 0; i < 2; ++i) {
        auto& tree = family->trees[i];
        if (!create(tree)) {
            error = -TU_ENOMEM;
            break;
        }
        error = servicefs::publish(*tree.instance, *context.mounts, targets[i]);
        if (error)
            break;
    }
    if (error) {
        close(*family);
        return error;
    }
    transaction = family->identity;
    return 0;
}

void cancel(uint64_t identity) {
    if (!identity)
        return;
    Guard guard;
    if (auto* node = views.find(identity))
        close(*static_cast<Family*>(node->object));
}

void retire(user::Process& process) {
    Guard guard;
    if (owns(process))
        close_all();
}

long control(unsigned operation, uintptr_t address) {
    auto& process = *user::current_task()->process;
    if (user::active_service_role(process) != service_image::Role::compatibility)
        return -TU_EPERM;
    if (operation > TU_COMPAT_REPLY || (operation == TU_COMPAT_ENROLL && address))
        return -TU_EINVAL;
    if (operation == TU_COMPAT_ENROLL) {
        Guard guard;
        if (user::active_service_role(process) != service_image::Role::compatibility)
            return -TU_EPERM;
        if (owner_pid && !owns(process)) {
            ProviderPin previous;
            previous.process = user::lookup(owner_pid);
            if (previous.process && owns(*previous.process) &&
                user::active_service_role(*previous.process) == service_image::Role::compatibility)
                return -TU_EBUSY;
            close_all();
        }
        owner_pid = process.pid;
        owner_incarnation = process.incarnation;
        owner_image = process.image_epoch;
        return 0;
    }
    if (operation == TU_COMPAT_REPLY) {
        tunix_compat_reply reply;
        if (!user::copy_from(*process.space, &reply, address, sizeof(reply)))
            return -TU_EFAULT;
        if (reply.reserved || reply.bytes > PTRDIFF_MAX || reply.error > 0 || reply.error < -4095 ||
            (reply.error && reply.bytes))
            return -TU_EINVAL;
        servicefs::Instance* tree = nullptr;
        {
            Guard guard;
            if (owns(process))
                if (auto* node = views.find(reply.instance / 2)) {
                    auto& family = *static_cast<Family*>(node->object);
                    tree = family.trees[reply.instance % 2].instance;
                    servicefs::retain(*tree);
                }
        }
        if (!tree)
            return -TU_EIO;

        // Retirement can close the pinned tree during copyin. The backend
        // checks the request identity again before publishing its snapshot.
        struct Payload {
            user::Space& space;
            uintptr_t address;
        } payload{*process.space, reply.data};

        vfs::Transfer transfer{
            &payload, nullptr, [](void* pointer, size_t, void* out, size_t bytes) {
                auto& payload = *static_cast<Payload*>(pointer);
                return user::copy_from(payload.space, out, payload.address, bytes);
            }};
        const auto result =
            servicefs::reply(*tree, reply.request, transfer, reply.bytes, reply.error);
        servicefs::release(tree);
        return result;
    }
    const auto deadline = clock::now() + 20000000; // Bound stop-pipe responsiveness/pruning.
    for (;;) {
        uint64_t observed;
        {
            Guard guard;
            if (!owns(process))
                return -TU_EIO;
            prune();
            observed = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
            while (auto* tree = next_ready()) {
                servicefs::Request request;
                const auto result = servicefs::fetch(*tree->instance, request, clock::now());
                if (result == -TU_EAGAIN)
                    continue;
                if (result)
                    return result;
                if (servicefs::has_pending(*tree->instance))
                    wake_tree(tree);
                const tunix_compat_request wire{tree->family->identity * 2 + tree->kind, request.id,
                                                request.key, 0};
                if (!user::copy_to(*process.space, address, &wire, sizeof(wire))) {
                    servicefs::requeue(*tree->instance, request.id);
                    return -TU_EFAULT;
                }
                return 0;
            }
        }
        const auto changed = [](void* value) {
            return __atomic_load_n(&generation, __ATOMIC_ACQUIRE) != *static_cast<uint64_t*>(value);
        };
        const auto waited = requests.wait(changed, &observed, deadline, true);
        if (waited != thread::WaitResult::ready)
            return waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
}
}
