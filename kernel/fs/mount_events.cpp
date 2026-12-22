// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "mount_namespace_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/heap.hpp>
#include <kernel/tuning.hpp>
#include <new>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
void mount_event_checkpoint(MountNamespace&);
}
#endif

namespace kernel::vfs::mount_detail {
PropagationGraph graph;
uint64_t epoch = 1;
MountNamespace* first_space;
static MountNamespace* last_space;

namespace {
struct OwnedGroup : PropagationGraph::State {
    task_resource::Ticket memory;
};
#if TUNIX_SELF_TESTS
size_t group_allocation_budget = SIZE_MAX;
#endif
}

#if TUNIX_SELF_TESTS
void group_test_budget(size_t count) {
    group_allocation_budget = count;
}
#endif

void release_groups(PropagationGraph::State* group) {
    while (group) {
        auto* owned = static_cast<OwnedGroup*>(group);
        group = group->retired_next;
        owned->~OwnedGroup();
        memory::deallocate(owned);
    }
}

PreparedGroup::~PreparedGroup() {
    release_groups(state_);
}

bool PreparedGroup::prepare() {
    if (state_)
        return true;
#if TUNIX_SELF_TESTS
    if (!group_allocation_budget)
        return false;
    if (group_allocation_budget != SIZE_MAX)
        --group_allocation_budget;
#endif
    task_resource::Ticket reservation;
    if (task_resource::reserve(reservation, task_resource::Kind::metadata,
                               task_resource::Origin::user,
                               sizeof(OwnedGroup)) != task_resource::Error::none)
        return false;
    auto* storage = memory::allocate(sizeof(OwnedGroup), alignof(OwnedGroup));
    if (!storage)
        return false;
    auto* owned = new (storage) OwnedGroup{};
    owned->memory = static_cast<task_resource::Ticket&&>(reservation);
    owned->memory.commit();
    state_ = owned;
    return true;
}

long PreparedGroup::publish(bool shared, uint64_t master, uint64_t& result) {
    if (!state_)
        return -TU_ENOMEM;
    const auto error = graph.create(*state_, shared, master, result);
    if (!error)
        state_ = nullptr;
    return error;
}

void changed() {
    if (epoch != UINT64_MAX)
        ++epoch;
}

bool try_retain(MountNamespace& space) {
    auto old = __atomic_load_n(&space.references, __ATOMIC_RELAXED);
    do {
        if (!old)
            return false;
        if (old == UINT32_MAX)
            debug::panic("mount-events", "namespace pin overflow");
    } while (!__atomic_compare_exchange_n(&space.references, &old, old + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    return true;
}

void register_space(MountNamespace& space) {
    if (space.registered)
        debug::panic("mount-events", "duplicate namespace publication");
    // IDs are reserved during preparation, so concurrent publishers can
    // finish out of order. Appending is the common case.
    auto* previous = last_space;
    while (previous && previous->identity > space.identity)
        previous = previous->previous;
    space.previous = previous;
    auto*& link = previous ? previous->next : first_space;
    space.next = link;
    if (link)
        link->previous = &space;
    else
        last_space = &space;
    link = &space;
    space.registered = true;
    changed();
}

void unregister_space(MountNamespace& space) {
    if (!space.registered)
        return;
    auto*& link = space.previous ? space.previous->next : first_space;
    if (link != &space)
        debug::panic("mount-events", "namespace registry lost owner");
    link = space.next;
    if (space.next)
        space.next->previous = space.previous;
    else
        last_space = space.previous;
    space.previous = space.next = nullptr;
    space.registered = false;
    changed();
}

void drop_groups(MountNamespace& space) {
    for (auto* view = space.topology.first(); view; view = view->published_next) {
        if (!view || !view->propagation)
            continue;
        graph.leave(view->propagation);
        view->propagation = 0;
    }
}

namespace {
struct Member {
    MountNamespace* space = nullptr;
    Path location; // Cover for attach, attachment root for detach.
    MountView* prepared = nullptr;
    MountView* retired = nullptr;
    uint64_t parent_group = 0;
};

struct Domain {
    MountNamespace* space = nullptr; // One owned reference, acquired under registry exclusion.
    uint64_t revision = 0;
    unsigned changes = 0;
};

struct GroupPlan {
    ObjectNode index;
    PreparedGroup storage;
    GroupPlan* master = nullptr;
    uint64_t created = 0;
    bool shared = false;
};

struct Plan {
    Member* members = nullptr;
    GroupPlan* groups = nullptr;
    ObjectIndex group_index;
    Domain* domains = nullptr;
    unsigned capacity = 0, count = 0, domain_count = 0, group_count = 0;
    unsigned origin = UINT32_MAX;
    uint64_t captured_epoch = 0;

    explicit Plan(unsigned limit, bool attach) : capacity(limit) {
        domains = static_cast<Domain*>(memory::allocate(sizeof(Domain) * limit, alignof(Domain)));
        members = static_cast<Member*>(memory::allocate(sizeof(Member) * limit, alignof(Member)));
        if (members)
            for (unsigned i = 0; i < limit; ++i)
                new (&members[i]) Member{};
        if (attach) {
            groups = static_cast<GroupPlan*>(
                memory::allocate(sizeof(GroupPlan) * limit, alignof(GroupPlan)));
        }
    }

    ~Plan() {
        if (members) {
            for (unsigned i = 0; i < capacity; ++i) {
                release(members[i].prepared);
                release_publication(members[i].retired);
                members[i].~Member();
            }
            memory::deallocate(members);
        }
        for (unsigned i = 0; i < group_count; ++i)
            groups[i].~GroupPlan();
        memory::deallocate(groups);
        for (unsigned i = 0; i < domain_count; ++i)
            release(domains[i].space);
        memory::deallocate(domains);
    }

    long add(MountNamespace& space, const Path& location, uint64_t parent_group) {
        if (count == capacity)
            return -TU_EAGAIN;
        // Capture visits the registry in identity order, so all members of
        // one namespace are contiguous and the lock list is already ordered.
        if (!domain_count || domains[domain_count - 1].space != &space) {
            if (!try_retain(space))
                return -TU_EAGAIN;
            new (&domains[domain_count++]) Domain{&space, space.topology.revision(), 0};
        }
        ++domains[domain_count - 1].changes;
        members[count].space = &space;
        members[count].location = location;
        members[count++].parent_group = parent_group;
        return 0;
    }

    GroupPlan* group(uint64_t id) {
        auto* node = group_index.find(id);
        return node ? static_cast<GroupPlan*>(node->object) : nullptr;
    }
};

struct Locks {
    Plan& plan;

    explicit Locks(Plan& p) : plan(p) {
        for (unsigned i = 0; i < plan.domain_count; ++i)
            if (!plan.domains[i].space->lock.lock())
                debug::panic("mount-events", "invalid transaction context");
    }

    ~Locks() {
        for (unsigned i = plan.domain_count; i; --i)
            plan.domains[i - 1].space->lock.unlock();
    }
};

template <class Visit> long visit_receivers(MountNamespace& source, const Path& path, Visit visit) {
    const auto origin_group = path.view()->propagation;
    if (!origin_group)
        return visit(source, *path.view());
    for (auto* space = first_space; space; space = space->next) {
        for (auto* view = space->topology.first(); view; view = view->published_next) {
            if (!view || !graph.receives(view->propagation, origin_group))
                continue;
            if (view->backing != path.view()->backing || view->root != path.view()->root)
                return -TU_EXDEV;
            if (auto error = visit(*space, *view))
                return error;
        }
    }
    return 0;
}

long measure_plan(MountNamespace& source, const Path& path, unsigned& count, uint64_t& revision) {
    NamespaceRead ancestry;
    if (!source.registered || !path.view() || !source.topology.contains(path.view()))
        return -TU_EXDEV;
    if (epoch == UINT64_MAX)
        return -TU_ENOSPC;
    revision = epoch;
    return visit_receivers(source, path, [&](MountNamespace&, MountView&) {
        ++count;
        return 0;
    });
}

long capture(Plan& plan, MountNamespace& source, const Path& path, bool attaching,
             uint64_t revision) {
    NamespaceRead ancestry;
    if (epoch != revision)
        return -TU_EAGAIN;
    const auto origin_group = path.view()->propagation;
    if (auto error = visit_receivers(source, path, [&](MountNamespace& space, MountView& view) {
            if (&space == &source && &view == path.view())
                plan.origin = plan.count;
            return plan.add(space, Path(view, attaching ? path.get() : view.root),
                            view.propagation);
        }))
        return error;
    if (plan.origin == UINT32_MAX)
        return -TU_EIO;
    if (attaching && origin_group) {
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto id = plan.members[i].parent_group;
            if (plan.group(id))
                continue;
            const auto* state = graph.get(id);
            if (!state)
                return -TU_EAGAIN;
            auto* group = new (&plan.groups[plan.group_count++]) GroupPlan{};
            group->shared = state->shared;
            if (!plan.group_index.insert(group->index, id, group))
                debug::panic("mount-events", "duplicate planned group");
        }
        // An orphan intermediate master has no receiving attachment. Connect
        // the new child to the nearest receiving ancestor, preserving direction.
        for (unsigned i = 0; i < plan.group_count; ++i) {
            auto& target = plan.groups[i];
            const auto parent = uint64_t(target.index.key);
            if (parent == origin_group)
                continue;
            auto master = graph.get(parent)->master;
            while (master && !(target.master = plan.group(master)))
                master = graph.get(master)->master;
            if (!master)
                return -TU_EIO;
        }
        if (!graph.can_create(plan.group_count))
            return -TU_ENOSPC;
    }
    plan.captured_epoch = epoch;
    return 0;
}

long validate(Plan& plan, bool attaching) {
    if (epoch != plan.captured_epoch)
        return -TU_EAGAIN;
    if (!graph.can_create(plan.group_count))
        return -TU_ENOSPC;
    const auto mount_limit = tuning::get(tuning::mount_max);
    for (unsigned i = 0; i < plan.domain_count; ++i) {
        auto& domain = plan.domains[i];
        if (!domain.space->registered || domain.space->topology.revision() != domain.revision)
            return -TU_EAGAIN;
        if (!domain.space->topology.can_advance(domain.changes) ||
            (attaching && uint64_t(domain.changes) + domain.space->topology.size() > mount_limit))
            return -TU_ENOSPC;
    }
    for (unsigned i = 0; i < plan.count; ++i) {
        auto& member = plan.members[i];
        auto& topology = member.space->topology;
        auto& path = member.location;
        if (!topology.contains(path.view()))
            return -TU_EAGAIN;
        if (attaching) {
            if (!directory(*path))
                return -TU_ENOTDIR;
            if (!__atomic_load_n(&path->linked, __ATOMIC_ACQUIRE))
                return -TU_ENOENT;
            if (path.get() == path.view()->root || !topology.cross(path).same_location(path))
                return -TU_EBUSY;
        } else if (!path.view()->covered || !topology.leaf(*path.view()))
            return -TU_EBUSY;
    }
    return 0;
}
}

long attach(MountNamespace& source, const Path& covered, const Path& root, Path& result,
            unsigned restrictions, const Path& boundary) {
    if ((restrictions & ~mount_restriction_mask) || result || !covered || !root ||
        !directory(*root) || root.get() != root->node->mount->root)
        return -TU_EINVAL;
    if (!root->node->mount->filesystem->mountable || !covered->node->mount->filesystem->mountpoints)
        return -TU_ENOTSUP;
    unsigned capacity = 0;
    uint64_t revision;
    if (auto error = measure_plan(source, covered, capacity, revision))
        return error;
    Plan plan(capacity, true);
    if (!plan.members || !plan.groups || !plan.domains)
        return -TU_ENOMEM;
    if (auto error = capture(plan, source, covered, true, revision))
        return error;
    for (unsigned i = 0; i < plan.count; ++i) {
        plan.members[i].prepared = make_view(root, plan.members[i].location,
                                             restrictions | covered.view()->restrictions |
                                                 (root.view() ? root.view()->restrictions : 0));
        if (!plan.members[i].prepared)
            return -TU_ENOMEM;
    }
    for (unsigned i = 0; i < plan.group_count; ++i)
        if (!plan.groups[i].storage.prepare())
            return -TU_ENOMEM;
#if TUNIX_SELF_TESTS
    mount_event_checkpoint(source);
#endif
    {
        NamespaceWrite ancestry;
        Locks locks(plan);
        if (auto error = validate(plan, true))
            return error;
        if (boundary && !source.topology.beneath(boundary, covered))
            return -TU_EPERM;
        if (auto* backend = root->node->mount->filesystem->deferred) {
            // A user mount must never publish into another namespace as a
            // side effect of the propagation graph.
            if (plan.count != 1 || covered.view()->propagation)
                return -TU_EPERM;
            if (backend->admit)
                if (auto error = backend->admit(root, covered))
                    return error;
        }
        // Master IDs precede their slave IDs, so indexed order is commit order.
        for (auto* node = plan.group_index.lower_bound(0); node;
             node = plan.group_index.lower_bound(node->key + 1)) {
            auto& group = *static_cast<GroupPlan*>(node->object);
            const auto master = group.master ? group.master->created : 0;
            if ((group.master && !master) ||
                group.storage.publish(group.shared, master, group.created))
                debug::panic("mount-events", "reserved group creation failed");
        }
        // All destinations and group reservations were checked above. Commit
        // has no allocation, callbacks or recoverable partial-publication path.
        for (unsigned i = 0; i < plan.count; ++i) {
            auto& member = plan.members[i];
            if (member.space->topology.insert(*member.prepared))
                debug::panic("mount-events", "validated attachment insertion failed");
            if (auto* group = plan.group(member.parent_group)) {
                if (graph.join(group->created))
                    debug::panic("mount-events", "reserved member failed");
                member.prepared->propagation = group->created;
            }
        }
        for (unsigned i = 0; i < plan.group_count; ++i)
            graph.release(plan.groups[i].created);
        changed();
        auto* view = plan.members[plan.origin].prepared;
        result = Path(*view, view->root);
    }
    return 0;
}

long detach(MountNamespace& source, const Path& attachment, bool busy, const Path& boundary) {
    if (!attachment || !attachment.view() || attachment.get() != attachment.view()->root)
        return -TU_EINVAL;
    unsigned capacity = 0;
    uint64_t revision;
    if (auto error = measure_plan(source, attachment, capacity, revision))
        return error;
    Plan plan(capacity, false);
    if (!plan.members || !plan.domains)
        return -TU_ENOMEM;
    if (auto error = capture(plan, source, attachment, false, revision))
        return error;
#if TUNIX_SELF_TESTS
    mount_event_checkpoint(source);
#endif
    {
        NamespaceWrite ancestry;
        Locks locks(plan);
        if (auto error = validate(plan, false))
            return error;
        if (boundary && !source.topology.beneath(boundary, attachment))
            return -TU_EPERM;
        if (busy) {
            for (unsigned i = 0; i < plan.count; ++i) {
                auto* view = plan.members[i].location.view();
                // Publication + plan + the caller's origin path. Extra pins
                // include open descriptions, cwd, images and concurrent walks.
                const unsigned expected = 2 + unsigned(i == plan.origin);
                if (__atomic_load_n(&view->references, __ATOMIC_ACQUIRE) != expected)
                    return -TU_EBUSY;
            }
        }
        if (busy) {
            auto* backing = attachment.view()->backing;
            unsigned live = 0;
            for (auto* space = first_space; space; space = space->next)
                for (auto* view = space->topology.first(); view; view = view->published_next)
                    if (view->backing == backing)
                        ++live;
            if (live == plan.count &&
                __atomic_load_n(&backing->retained_views, __ATOMIC_ACQUIRE) == plan.count &&
                backing->filesystem->can_unmount)
                if (auto error = backing->filesystem->can_unmount(*attachment->node))
                    return error;
        }
        for (unsigned i = 0; i < plan.count; ++i) {
            auto& member = plan.members[i];
            auto* view = member.location.view();
            if (view->propagation) {
                graph.leave(view->propagation);
                view->propagation = 0;
            }
            if (member.space->topology.remove(*view, member.retired))
                debug::panic("mount-events", "validated attachment removal failed");
        }
        changed();
    }
    return 0;
}
}

namespace kernel::vfs {
size_t mount_propagation_groups() {
    NamespaceRead ancestry;
    return mount_detail::graph.size();
}

long namespace_propagation(MountNamespace& space, const Path& path, MountPropagation mode,
                           const Path& master) {
    using namespace mount_detail;
    if (!path || !path.view() || path.get() != path.view()->root)
        return -TU_EINVAL;
    const bool slave = mode == MountPropagation::slave || mode == MountPropagation::shared_slave;
    if (mode != MountPropagation::private_mount && mode != MountPropagation::shared && !slave)
        return -TU_EINVAL;
    if (!slave && master)
        return -TU_EINVAL;
    PreparedGroup prepared;
    if (mode != MountPropagation::private_mount)
        prepared.prepare();
    NamespaceWrite ancestry;
    if (!space.lock.lock())
        debug::panic("mount-events", "invalid policy context");

    struct Unlock {
        MountNamespace& space;

        ~Unlock() {
            space.lock.unlock();
        }
    } unlock{space};

    if (!space.registered || !space.topology.contains(path.view()))
        return -TU_EXDEV;
    if (epoch == UINT64_MAX || !space.topology.can_advance(1))
        return -TU_ENOSPC;
    auto* view = path.view();
    const auto old = view->propagation;
    if (mode == MountPropagation::private_mount) {
        if (!old)
            return 0;
        graph.leave(old);
        view->propagation = 0;
    } else if (mode == MountPropagation::shared && old) {
        if (graph.get(old)->shared)
            return 0;
        if (graph.make_shared(old))
            debug::panic("mount-events", "lost sharing group");
    } else {
        uint64_t upstream = 0;
        if (slave) {
            if (!master || !master.view() || !master.view()->publication ||
                !master.view()->propagation || master.view() == view ||
                master.get() != master.view()->root || master.view()->root != view->root ||
                master.view()->backing != view->backing)
                return -TU_EINVAL;
            upstream = master.view()->propagation;
            if (old && upstream != old && graph.receives(upstream, old))
                return -TU_ELOOP;
        }
        uint64_t fresh = 0;
        if (auto error = prepared.publish(mode != MountPropagation::slave, upstream, fresh))
            return error;
        if (graph.join(fresh))
            debug::panic("mount-events", "fresh policy group failed");
        if (old)
            graph.leave(old);
        view->propagation = fresh;
        graph.release(fresh);
    }
    if (space.topology.touch())
        debug::panic("mount-events", "policy revision exhausted");
    changed();
    return 0;
}
}

namespace kernel::vfs {
long namespace_isolate(MountNamespace& space) {
    NamespaceWrite ancestry;
    if (!space.lock.lock())
        debug::panic("mount-events", "invalid isolation context");
    long result = 0;
    if (!space.topology.can_advance(1) || mount_detail::epoch == UINT64_MAX)
        result = -TU_ENOSPC;
    else {
        // One atomic policy change; no peer receives an event when a member
        // elects to leave its groups. Existing mounts and restrictions survive.
        mount_detail::drop_groups(space);
        space.topology.touch();
        mount_detail::changed();
    }
    space.lock.unlock();
    return result;
}
}

namespace kernel::vfs {
void namespace_retire_backing(Mount& backing) {
    if (backing.filesystem->mountpoints)
        debug::panic("mount-retire", "invalid provider retirement contract");
    MountView* retired = nullptr;
    {
        NamespaceWrite admission;
        // The registry is already ordered by identity. Global exclusion keeps
        // even zero-reference owners alive until their final drain can run.
        for (auto* space = mount_detail::first_space; space; space = space->next)
            if (!space->lock.lock())
                debug::panic("mount-retire", "invalid context");
        for (auto* space = mount_detail::first_space; space; space = space->next) {
            auto& table = space->topology;
            for (auto* next = table.first(); next;) {
                auto* view = next;
                next = view->published_next;
                if (view->backing != &backing || !view->covered)
                    continue;
                if (view->propagation) {
                    mount_detail::graph.leave(view->propagation);
                    view->propagation = 0;
                }
                MountView* removed = nullptr;
                if (table.remove(*view, removed, true))
                    debug::panic("mount-retire", "nonleaf restricted provider view");
                removed->retirement_next = retired;
                retired = removed; // Use the detached record as scratch.
            }
        }
        if (retired)
            mount_detail::changed();
        for (auto* space = mount_detail::last_space; space; space = space->previous)
            space->lock.unlock();
    }
    while (retired) {
        auto* removed = retired;
        retired = removed->retirement_next;
        removed->retirement_next = nullptr;
        release_publication(removed);
    }
}
}

namespace kernel::vfs {
Path namespace_backing(uint64_t device) {
    NamespaceRead admission;
    for (auto* space = mount_detail::first_space; space; space = space->next)
        for (auto* view = space->topology.first(); view; view = view->published_next)
            if (view->backing->device == device)
                // A worker attachment may begin below the filesystem root.
                return Path(view->backing->root);
    return {};
}
}
