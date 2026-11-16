#include "mount_namespace_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <new>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
void mount_event_checkpoint(MountNamespace&);
}
#endif

namespace kernel::vfs::mount_detail {
PropagationGraph graph;
uint64_t epoch = 1;
MountNamespace* spaces[max_mount_namespaces]{};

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
    for (auto& slot : spaces) {
        if (slot)
            continue;
        slot = &space;
        space.registered = true;
        changed();
        return;
    }
    debug::panic("mount-events", "reserved namespace slot lost");
}

void unregister_space(MountNamespace& space) {
    if (!space.registered)
        return;
    for (auto& slot : spaces) {
        if (slot != &space)
            continue;
        slot = nullptr;
        space.registered = false;
        changed();
        return;
    }
    debug::panic("mount-events", "namespace registry lost owner");
}

void drop_groups(MountNamespace& space) {
    for (unsigned i = 0; i < MountTopology::capacity; ++i) {
        auto* view = space.topology.borrow(i);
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
    uint64_t parent = 0, master_parent = 0, created = 0;
    bool shared = false;
};

struct Plan {
    Member* members = nullptr;
    GroupPlan* groups = nullptr;
    Domain domains[max_mount_namespaces]{};
    unsigned capacity = 0, count = 0, domain_count = 0, group_count = 0;
    unsigned origin = UINT32_MAX;
    uint64_t captured_epoch = 0;

    explicit Plan(unsigned limit, bool attach) : capacity(limit) {
        members = static_cast<Member*>(memory::allocate(sizeof(Member) * limit, alignof(Member)));
        if (members)
            for (unsigned i = 0; i < limit; ++i)
                new (&members[i]) Member{};
        if (attach) {
            groups = static_cast<GroupPlan*>(
                memory::allocate(sizeof(GroupPlan) * limit, alignof(GroupPlan)));
            if (groups)
                for (unsigned i = 0; i < limit; ++i)
                    new (&groups[i]) GroupPlan{};
        }
    }

    ~Plan() {
        if (members) {
            for (unsigned i = 0; i < capacity; ++i) {
                release(members[i].prepared);
                release(members[i].retired);
                members[i].~Member();
            }
            memory::deallocate(members);
        }
        memory::deallocate(groups);
        for (unsigned i = 0; i < domain_count; ++i)
            release(domains[i].space);
    }

    long add(MountNamespace& space, const Path& location, uint64_t parent_group) {
        if (count == capacity)
            return -TU_EAGAIN;
        unsigned domain = 0;
        while (domain < domain_count && domains[domain].space != &space)
            ++domain;
        if (domain == domain_count) {
            if (domain_count == max_mount_namespaces || !try_retain(space))
                return -TU_EAGAIN;
            domains[domain_count++] = {&space, space.topology.revision(), 0};
        }
        ++domains[domain].changes;
        members[count].space = &space;
        members[count].location = location;
        members[count++].parent_group = parent_group;
        return 0;
    }

    GroupPlan* group(uint64_t id) {
        for (unsigned i = 0; i < group_count; ++i)
            if (groups[i].parent == id)
                return &groups[i];
        return nullptr;
    }

    void sort_domains() {
        for (unsigned i = 1; i < domain_count; ++i) {
            auto current = domains[i];
            unsigned j = i;
            while (j && domains[j - 1].space->identity > current.space->identity) {
                domains[j] = domains[j - 1];
                --j;
            }
            domains[j] = current;
        }
    }
};

struct Locks {
    Plan& plan;

    explicit Locks(Plan& p) : plan(p) {
        plan.sort_domains();
        for (unsigned i = 0; i < plan.domain_count; ++i)
            if (!plan.domains[i].space->lock.lock())
                debug::panic("mount-events", "invalid transaction context");
    }

    ~Locks() {
        for (unsigned i = plan.domain_count; i; --i)
            plan.domains[i - 1].space->lock.unlock();
    }
};

long capture(Plan& plan, MountNamespace& source, const Path& path, bool attaching) {
    NamespaceRead ancestry;
    if (!source.registered || !path.view() || !source.topology.contains(path.view()))
        return -TU_EXDEV;
    if (epoch == UINT64_MAX)
        return -TU_ENOSPC;
    const auto origin_group = path.view()->propagation;
    if (!origin_group) {
        if (auto error = plan.add(source, path, 0))
            return error;
        plan.origin = 0;
    } else {
        for (auto* space : spaces) {
            if (!space)
                continue;
            for (unsigned i = 0; i < MountTopology::capacity; ++i) {
                auto* view = space->topology.borrow(i);
                if (!view || !graph.receives(view->propagation, origin_group))
                    continue;
                if (view->backing != path.view()->backing || view->root != path.view()->root)
                    return -TU_EXDEV;
                auto location = Path(*view, attaching ? path.get() : view->root);
                if (space == &source && view == path.view())
                    plan.origin = plan.count;
                if (auto error = plan.add(*space, location, view->propagation))
                    return error;
            }
        }
    }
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
            plan.groups[plan.group_count++] = {id, 0, 0, state->shared};
        }
        // An orphan intermediate master has no receiving attachment. Connect
        // the new child to the nearest receiving ancestor, preserving direction.
        for (unsigned i = 0; i < plan.group_count; ++i) {
            auto& target = plan.groups[i];
            if (target.parent == origin_group)
                continue;
            auto master = graph.get(target.parent)->master;
            while (master && !plan.group(master))
                master = graph.get(master)->master;
            if (!master)
                return -TU_EIO;
            target.master_parent = master;
        }
        if (!graph.can_create(plan.group_count))
            return -TU_ENOSPC;
    }
    plan.captured_epoch = epoch;
    return 0;
}

bool beneath(const MountTopology& table, const Path& boundary, const Path& target) {
    if (!boundary)
        return true; // Trusted callers retain their existing API.
    if (!table.contains(boundary.view()) || !table.contains(target.view()))
        return false;
    auto at = target;
    for (unsigned depth = 0; at && depth < TU_PATH_MAX; ++depth) {
        if (at.same_location(boundary))
            return true;
        auto parent = table.parent(at);
        if (at.same_location(parent))
            break;
        at = static_cast<Path&&>(parent);
    }
    return false;
}

long validate(Plan& plan, bool attaching) {
    if (epoch != plan.captured_epoch)
        return -TU_EAGAIN;
    if (!graph.can_create(plan.group_count))
        return -TU_ENOSPC;
    for (unsigned i = 0; i < plan.domain_count; ++i) {
        auto& domain = plan.domains[i];
        if (!domain.space->registered || domain.space->topology.revision() != domain.revision)
            return -TU_EAGAIN;
        if (!domain.space->topology.can_advance(domain.changes) ||
            (attaching && domain.changes > MountTopology::capacity - domain.space->topology.size()))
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
    unsigned capacity;
    {
        NamespaceRead ancestry;
        if (!covered.view() || !source.topology.contains(covered.view()))
            return -TU_EXDEV;
        capacity = covered.view()->propagation ? max_retained_mount_views : 1;
    }
    Plan plan(capacity, true);
    if (!plan.members || !plan.groups)
        return -TU_ENOMEM;
    if (auto error = capture(plan, source, covered, true))
        return error;
    for (unsigned i = 0; i < plan.count; ++i) {
        plan.members[i].prepared = make_view(root, plan.members[i].location,
                                             restrictions | covered.view()->restrictions |
                                                 (root.view() ? root.view()->restrictions : 0));
        if (!plan.members[i].prepared)
            return -TU_ENOMEM;
    }
#if TUNIX_SELF_TESTS
    mount_event_checkpoint(source);
#endif
    {
        NamespaceWrite ancestry;
        Locks locks(plan);
        if (auto error = validate(plan, true))
            return error;
        if (!beneath(source.topology, boundary, covered))
            return -TU_EPERM;
        unsigned built = 0;
        while (built < plan.group_count) {
            const auto before = built;
            for (unsigned i = 0; i < plan.group_count; ++i) {
                auto& group = plan.groups[i];
                if (group.created)
                    continue;
                auto* master = plan.group(group.master_parent);
                if (master && !master->created)
                    continue;
                if (graph.create(group.shared, master ? master->created : 0, group.created))
                    debug::panic("mount-events", "reserved group creation failed");
                ++built;
            }
            if (before == built)
                debug::panic("mount-events", "cyclic propagation plan");
        }
        // All destinations and static graph capacity were checked above. Commit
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
    unsigned capacity;
    {
        NamespaceRead ancestry;
        if (!source.topology.contains(attachment.view()))
            return -TU_EXDEV;
        capacity = attachment.view()->propagation ? max_retained_mount_views : 1;
    }
    Plan plan(capacity, false);
    if (!plan.members)
        return -TU_ENOMEM;
    if (auto error = capture(plan, source, attachment, false))
        return error;
#if TUNIX_SELF_TESTS
    mount_event_checkpoint(source);
#endif
    {
        NamespaceWrite ancestry;
        Locks locks(plan);
        if (auto error = validate(plan, false))
            return error;
        if (!beneath(source.topology, boundary, attachment))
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
            for (auto* space : spaces)
                if (space)
                    for (unsigned i = 0; i < MountTopology::capacity; ++i)
                        if (auto* view = space->topology.borrow(i);
                            view && view->backing == backing)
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
unsigned mount_propagation_groups() {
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
        if (auto error = graph.create(mode != MountPropagation::slave, upstream, fresh))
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
void namespace_retire_backing(Mount& backing, MountView** retired) {
    if (!retired || backing.filesystem->mountpoints)
        debug::panic("mount-retire", "invalid provider retirement contract");
    unsigned count = 0;
    {
        NamespaceWrite admission;
        MountNamespace* spaces[max_mount_namespaces];
        unsigned used = 0;
        for (auto* space : mount_detail::spaces) {
            if (!space)
                continue;
            unsigned at = used;
            while (at && spaces[at - 1]->identity > space->identity) {
                spaces[at] = spaces[at - 1];
                --at;
            }
            spaces[at] = space;
            ++used;
        }
        // Admission keeps borrowed owners alive, including zero-reference owners
        // awaiting drain. Pin reclamation and backend callbacks stay outside it.
        for (unsigned i = 0; i < used; ++i)
            if (!spaces[i]->lock.lock())
                debug::panic("mount-retire", "invalid context");
        for (unsigned i = 0; i < used; ++i) {
            auto& table = spaces[i]->topology;
            for (unsigned slot = 0; slot < MountTopology::capacity; ++slot) {
                auto* view = table.borrow(slot);
                if (!view || view->backing != &backing || !view->covered)
                    continue;
                if (view->propagation) {
                    mount_detail::graph.leave(view->propagation);
                    view->propagation = 0;
                }
                retired[count] = nullptr;
                if (table.remove(*view, retired[count], true))
                    debug::panic("mount-retire", "nonleaf restricted provider view");
                ++count;
            }
        }
        if (count)
            mount_detail::changed();
        while (used)
            spaces[--used]->lock.unlock();
    }
    for (unsigned i = 0; i < count; ++i) {
        release(retired[i]);
        retired[i] = nullptr;
    }
}
}

namespace kernel::vfs {
bool namespace_has_backing(Mount& backing) {
    NamespaceRead admission;
    for (auto* space : mount_detail::spaces)
        if (space)
            for (unsigned i = 0; i < MountTopology::capacity; ++i)
                if (auto* view = space->topology.borrow(i); view && view->backing == &backing)
                    return true;
    return false;
}
}

namespace kernel::vfs {
Path namespace_backing(uint64_t device) {
    NamespaceRead admission;
    for (auto* space : mount_detail::spaces)
        if (space)
            for (unsigned i = 0; i < MountTopology::capacity; ++i)
                if (auto* view = space->topology.borrow(i); view && view->backing->device == device)
                    return Path(view->root);
    return {};
}
}
