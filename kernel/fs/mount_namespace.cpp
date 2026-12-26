// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "mount_namespace_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/object_index.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/tuning.hpp>
#include <kernel/volume_selector.hpp>
#include <new>

namespace kernel::vfs {
struct NamespaceCharge {
    ObjectNode lookup;
    size_t count = 0;
};

size_t mount_namespace_uid_default() {
    // Linux initializes namespace ucounts to half its estimated threads-max.
    // Its x86-64 baseline uses four 4-KiB pages per kernel stack and one eighth
    // of boot-available RAM for those stacks. Use Tunix's managed-page count.
    const auto limit = memory::pages.managed_pages() / 64;
    constexpr size_t min_count = 10;              // Linux MIN_THREADS / 2.
    constexpr size_t max_count = 0x3fffffffu / 2; // Linux FUTEX_TID_MASK / 2.
    return limit < min_count ? min_count : limit > max_count ? max_count : limit;
}

#if TUNIX_SELF_TESTS
// Test-controlled preparation barrier; absent from production kernels.
void mount_namespace_clone_checkpoint(MountNamespace&);
#endif

namespace {
size_t namespace_count, view_count;
uint64_t next_namespace = 1, next_view = 1;
MountNamespace* boot_space;
SpinLock boot_lock;
SpinLock charge_lock;
ObjectIndex uid_charges;

struct OwnedView : MountView {
    task_resource::Ticket memory;
};

#if TUNIX_SELF_TESTS
size_t view_allocation_budget = SIZE_MAX;
#endif

uint64_t identity(uint64_t& next) {
    auto old = __atomic_load_n(&next, __ATOMIC_RELAXED);
    do {
        if (old == UINT64_MAX)
            return 0;
    } while (!__atomic_compare_exchange_n(&next, &old, old + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    return old;
}

struct Read {
    MountNamespace& owner;
    unsigned token;

    explicit Read(MountNamespace& space) : owner(space) {
        if (!owner.lock.lock_shared(token))
            debug::panic("mount-namespace", "invalid read context");
    }

    ~Read() {
        owner.lock.unlock_shared(token);
    }
};

struct Write {
    MountNamespace& owner;

    explicit Write(MountNamespace& space) : owner(space) {
        if (!owner.lock.lock())
            debug::panic("mount-namespace", "invalid write context");
    }

    ~Write() {
        owner.lock.unlock();
    }
};

long reserve_uid(uint32_t uid, NamespaceCharge*& result) {
    NamespaceCharge* candidate = nullptr;
    long error = 0;
    for (;;) {
        {
            LockedIrq guard(charge_lock);
            const auto limit = tuning::get(tuning::mount_namespace_uid_max);
            auto* node = uid_charges.find(uid);
            auto* charge = node ? static_cast<NamespaceCharge*>(node->object) : candidate;
            if (!limit || (charge && charge->count >= limit)) {
                error = -TU_ENOSPC;
                break;
            }
            if (charge) {
                if (!node) {
                    if (!uid_charges.insert(charge->lookup, uid, charge))
                        debug::panic("mount-namespace", "duplicate creator charge");
                    candidate = nullptr;
                }
                ++charge->count;
                result = charge;
                break;
            }
        }
        auto* storage = memory::allocate(sizeof(NamespaceCharge), alignof(NamespaceCharge));
        if (!storage)
            return -TU_ENOMEM;
        candidate = new (storage) NamespaceCharge{};
    }
    memory::deallocate(candidate);
    return error;
}

void release_uid(NamespaceCharge& charge) {
    {
        LockedIrq guard(charge_lock);
        if (--charge.count)
            return;
        if (!uid_charges.remove(charge.lookup))
            debug::panic("mount-namespace", "lost creator charge");
    }
    memory::deallocate(&charge);
}

long allocate_namespace(MountNamespace*& result, uint32_t uid = 0) {
    NamespaceCharge* charge = nullptr;
    if (const auto error = reserve_uid(uid, charge))
        return error;
    task_resource::Ticket reservation;
    if (task_resource::reserve(reservation, task_resource::Kind::metadata,
                               task_resource::Origin::user,
                               sizeof(MountNamespace)) != task_resource::Error::none) {
        release_uid(*charge);
        return -TU_ENOMEM;
    }
    auto* storage = memory::allocate(sizeof(MountNamespace), alignof(MountNamespace));
    if (!storage) {
        release_uid(*charge);
        return -TU_ENOMEM;
    }
    const auto id = identity(next_namespace);
    if (!id) {
        memory::deallocate(storage);
        release_uid(*charge);
        return -TU_EOVERFLOW;
    }
    auto* space = new (storage) MountNamespace{};
    space->memory = static_cast<task_resource::Ticket&&>(reservation);
    space->memory.commit();
    space->identity = id;
    space->charge = charge;
    __atomic_add_fetch(&namespace_count, size_t(1), __ATOMIC_RELEASE);
    result = space;
    return 0;
}

MountView* allocate_view(const Path& root, const Path& covered, unsigned restrictions = 0) {
    if (!prepare_mount_ancestry(*root->node->mount))
        return nullptr;
#if TUNIX_SELF_TESTS
    if (!view_allocation_budget)
        return nullptr;
    if (view_allocation_budget != SIZE_MAX)
        --view_allocation_budget;
#endif
    task_resource::Ticket reservation;
    if (task_resource::reserve(reservation, task_resource::Kind::metadata,
                               task_resource::Origin::user,
                               sizeof(OwnedView)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(OwnedView), alignof(OwnedView));
    const auto id = identity(next_view);
    if (!storage || !id) {
        memory::deallocate(storage);
        return nullptr;
    }
    auto* view = new (storage) OwnedView{};
    view->memory = static_cast<task_resource::Ticket&&>(reservation);
    view->memory.commit();
    view->identity = id;
    view->restrictions = restrictions | (covered.view() ? covered.view()->restrictions : 0);
    view->root = root.get();
    view->backing = root->node->mount;
    retain(*view->root);
    __atomic_add_fetch(&view->backing->retained_views, 1u, __ATOMIC_RELEASE);
    view->covered = covered;
    view->destroy = [](MountView* value) {
        auto* owned = static_cast<OwnedView*>(value);
        owned->~OwnedView();
        memory::deallocate(owned);
        __atomic_sub_fetch(&view_count, size_t(1), __ATOMIC_RELEASE);
    };
    __atomic_add_fetch(&view_count, size_t(1), __ATOMIC_RELEASE);
    return view;
}

bool backing_root(const Path& root) {
    return root && directory(*root) && root.get() == root->node->mount->root;
}

// Preparation pins are independent from publication pins. Drop them after
// releasing all topology locks, on both successful commit and rollback.
void release_views(MountView* retired) {
    while (retired) {
        auto* view = retired;
        retired = view->retirement_next;
        view->retirement_next = nullptr;
        release_publication(view);
    }
}

struct Prepared {
    MountNamespace* space = nullptr;
    OwnedArray<MountView*> views;
    MountView* retired = nullptr;

    ~Prepared() {
        release(space);
        release_views(retired);
        for (auto* view : views)
            release(view);
    }
};
}

#if TUNIX_SELF_TESTS
// Bootstrap tests select partial preparation failures before user tasks exist.
void mount_view_test_budget(size_t count) {
    view_allocation_budget = count;
}
#endif

MountView* mount_detail::make_view(const Path& root, const Path& covered, unsigned restrictions) {
    return allocate_view(root, covered, restrictions);
}

void retain(MountNamespace& space) {
    auto old = __atomic_load_n(&space.references, __ATOMIC_RELAXED);
    do {
        if (!old || old == UINT32_MAX)
            debug::panic("mount-namespace", "invalid reference acquisition");
    } while (!__atomic_compare_exchange_n(&space.references, &old, old + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
}

void release(MountNamespace* space) {
    if (!space)
        return;
    const auto old = __atomic_fetch_sub(&space->references, 1u, __ATOMIC_ACQ_REL);
    if (!old)
        debug::panic("mount-namespace", "reference underflow");
    if (old != 1)
        return;
    MountView* retired;
    {
        NamespaceWrite ancestry;
        Write topology(*space);
        mount_detail::unregister_space(*space);
        mount_detail::drop_groups(*space);
        retired = space->topology.drain();
    }
    release_views(retired);
    auto* charge = space->charge;
    space->~MountNamespace();
    memory::deallocate(space);
    release_uid(*charge);
    __atomic_sub_fetch(&namespace_count, size_t(1), __ATOMIC_RELEASE);
}

void namespace_read_lock(MountNamespace& space, unsigned& token) {
    if (!space.lock.lock_shared(token))
        debug::panic("mount-namespace", "invalid VFS lease context");
}

void namespace_read_unlock(MountNamespace& space, unsigned token) {
    space.lock.unlock_shared(token);
}

const MountTopology& namespace_topology_locked(MountNamespace& space) {
    return space.topology;
}

uint64_t namespace_revision(const MountNamespace& space) {
    return space.topology.revision();
}

ipc::PollSource& namespace_changes(MountNamespace& space) {
    return space.changes;
}

uint64_t namespace_identity(const MountNamespace& space) {
    return space.identity;
}

MountNamespaceUsage mount_namespace_usage() {
    return {__atomic_load_n(&namespace_count, __ATOMIC_ACQUIRE),
            __atomic_load_n(&view_count, __ATOMIC_ACQUIRE)};
}

MountNamespace* acquire_boot_namespace() {
    LockedIrq guard(boot_lock);
    if (boot_space)
        retain(*boot_space);
    return boot_space;
}

long initialize_boot_namespace(const Path& disk, unsigned restrictions) {
    unsigned capacity = 0, count = 0;
    if (auto error = boot_mount_snapshot(nullptr, 0, capacity))
        return error;
    OwnedArray<BootMount> mounts;
    if (capacity == UINT32_MAX || !mounts.allocate(size_t(capacity) + unsigned(bool(disk))))
        return -TU_ENOMEM;
    if (auto error = boot_mount_snapshot(mounts.data, capacity, count))
        return error;
    if (disk) {
        // Build the complete destination before changing legacy covers or PID 1.
        // Boot snapshot starts with the embedded root and its devfs.
        if (count < 2)
            return -TU_EBUSY;
        Path recovery, dev;
        const auto& ops = *disk->node->mount->filesystem;
        if (auto error = ops.lookup(*disk, "recovery", recovery))
            return error;
        if (auto error = ops.lookup(*disk, "dev", dev))
            return error;
        mounts[count++] = {mounts[0].root, recovery};
        mounts[0].root = disk;
        mounts[1].covered = dev;
    }
    Prepared prepared;
    if (const auto error = allocate_namespace(prepared.space))
        return error;
    OwnedArray<unsigned> order;
    if (!order.allocate(count) || !prepared.views.allocate(count))
        return -TU_ENOMEM;
    unsigned built = 0;
    while (built < count) {
        const auto before = built;
        for (unsigned i = 0; i < count; ++i) {
            if (prepared.views[i])
                continue;
            Path covered;
            if (i) {
                if (!mounts[i].covered)
                    return -TU_EINVAL;
                unsigned parent = 0;
                while (parent < count &&
                       (!prepared.views[parent] ||
                        prepared.views[parent]->backing != mounts[i].covered->node->mount))
                    ++parent;
                if (parent == count)
                    continue;
                covered = Path(*prepared.views[parent], mounts[i].covered.get());
            }
            prepared.views[i] = allocate_view(mounts[i].root, covered, i ? 0 : restrictions);
            if (!prepared.views[i])
                return -TU_ENOMEM;
            order[built++] = i;
        }
        if (before == built)
            return -TU_EXDEV;
    }
    {
        NamespaceWrite ancestry;
        if (mount_detail::epoch == UINT64_MAX)
            return -TU_ENOSPC;
        for (unsigned i = 0; i < count; ++i)
            if (auto error = prepared.space->topology.insert(*prepared.views[order[i]])) {
                prepared.retired = prepared.space->topology.drain();
                return error;
            }
        mount_detail::register_space(*prepared.space);
    }
    if (disk)
        if (auto error = publish_boot_root(disk))
            return error;
    MountNamespace* old;
    {
        LockedIrq guard(boot_lock);
        old = boot_space;
        boot_space = prepared.space;
    }
    release(old);
    prepared.space = nullptr;
    return 0;
}

long create_mount_namespace(const Path& root, MountNamespace*& result, unsigned restrictions) {
    if ((restrictions & ~mount_restriction_mask) || result || !backing_root(root))
        return -TU_EINVAL;
    Prepared prepared;
    if (const auto error = allocate_namespace(prepared.space))
        return error;
    if (!prepared.views.allocate(1))
        return -TU_ENOMEM;
    prepared.views[0] =
        allocate_view(root, {}, restrictions | (root.view() ? root.view()->restrictions : 0));
    if (!prepared.views[0])
        return -TU_ENOMEM;
    {
        NamespaceWrite ancestry;
        if (mount_detail::epoch == UINT64_MAX)
            return -TU_ENOSPC;
        if (auto error = prepared.space->topology.insert(*prepared.views[0]))
            return error;
        mount_detail::register_space(*prepared.space);
    }
    result = prepared.space;
    prepared.space = nullptr;
    return 0;
}

Path namespace_root(MountNamespace& space) {
    NamespaceRead ancestry;
    Read topology(space);
    return space.topology.root();
}

long namespace_attach(MountNamespace& space, const Path& covered, const Path& root, Path& result,
                      unsigned restrictions, const Path& boundary) {
    return mount_detail::attach(space, covered, root, result, restrictions, boundary);
}

long namespace_detach(MountNamespace& space, const Path& attachment) {
    return mount_detail::detach(space, attachment);
}

long namespace_unmount(MountNamespace& space, const Path& path, const Path& boundary) {
    return mount_detail::detach(space, path, true, boundary);
}

bool namespace_beneath(MountNamespace& space, const Path& boundary, const Path& target) {
    NamespaceRead lease(&space, boundary, target);
    return namespace_topology_locked(space).beneath(boundary, target);
}

long namespace_sync(MountNamespace& space) {
    long first_error = 0;
    uintptr_t next = 0;
    for (;;) {
        Path root;
        {
            Read topology(space);
            // The secondary key is the view identity. Advance past every
            // alias of this backing without staging a copy of the namespace.
            auto* view = space.topology.view_by_backing_at_least(next);
            if (!view)
                break;
            next = uintptr_t(view->backing) + 1;
            if (!view->backing->filesystem->sync_backing || view->backing->read_only)
                continue;
            root = Path(*view, view->root); // Keep final-view retirement behind the flush.
        }
        const auto error = root->node->mount->filesystem->sync_backing(*root->node, nullptr);
        if (error && !first_error)
            first_error = error;
    }
    return first_error;
}

long namespace_snapshot(MountNamespace& space, tunix_mount_record* rows, unsigned capacity,
                        unsigned& count) {
    if (!rows) {
        Read topology(space);
        count = space.topology.size();
        return 0;
    }
    // Caller allocates storage before taking the namespace lease. No backend IO
    // or retained Path escapes this capture; reading the resulting FD is inert.
    NamespaceRead lease(&space);
    const auto& table = namespace_topology_locked(space);
    if (capacity < table.size()) {
        count = table.size();
        return -TU_EAGAIN;
    }
    count = 0;
    for (auto* view = table.first(); view; view = view->published_next) {
        auto& row = rows[count++];
        row = {};
        row.namespace_id = namespace_identity(space);
        row.attachment = view->identity;
        row.filesystem = view->backing->device;
        // The selected generation already supplied this immutable name.
        // Avoid rejoining every mount with every live partition on each poll.
        const auto& source = view->backing->storage_observation;
        if (source.number)
            storage::volume_name(row.source, source.disk, source.number);
        row.parent = view->covered ? view->covered.view()->identity : 0;
        const Path root(*view, view->root);
        row.options =
            mount_information_flags(mount_restrictions(root)) | view->backing->filesystem_options;
        const auto* name = view->backing->filesystem->name;
        unsigned n = 0;
        while (name[n] && n + 1 < sizeof(row.type)) {
            row.type[n] = name[n];
            ++n;
        }
        if (auto bytes = path_scoped_locked(table, root, row.target, sizeof(row.target)); bytes < 0)
            return bytes;
    }
    return 0;
}

long namespace_resolve(MountNamespace& space, const Path& base, const char* name, Path& result,
                       const security::Credentials* credentials, bool confined, bool follow_final) {
    NamespaceRead ancestry(&space, base);
    return resolve_scoped_locked(space.topology, base, name, result, credentials, confined,
                                 follow_final);
}

long namespace_path(MountNamespace& space, const Path& path, char* output, size_t capacity) {
    NamespaceRead ancestry(&space, path);
    return path_scoped_locked(space.topology, path, output, capacity);
}

// A private worker root has no propagation or device authority. Explicit
// projections cover directories on that root, never directories inside an
// earlier projection or a hidden backing mount. Caller owns the write gate.
static long publish_projection(MountNamespace& destination, MountView& view,
                               bool logical_device_child = false) {
    const auto& target = view.covered;
    if (!destination.topology.rooted() ||
        (target.view() != destination.topology.root().view() &&
         !(logical_device_child && target.view() &&
           target.view()->root == worker_devices().get())) ||
        !destination.topology.beneath(destination.topology.root(), target, true))
        return -TU_EXDEV;
    if (mount_detail::epoch == UINT64_MAX)
        return -TU_ENOSPC;
    auto error = destination.topology.insert(view);
    if (!error)
        mount_detail::changed();
    return error;
}

long project_worker_devices(MountNamespace& destination, const Path& target) {
    if (!target || !directory(*target))
        return -TU_ENOTDIR;
    const auto source = worker_devices();
    auto* view = allocate_view(source, {}, mount_readonly | mount_noexec | mount_nosuid);
    if (!view)
        return -TU_ENOMEM;
    view->covered = target;
    long result;
    {
        NamespaceWrite ancestry;
        Write to(destination);
        result = publish_projection(destination, *view);
    }
    release(view);
    return result;
}

long project_scratch(MountNamespace& destination, const Path& target,
                     const security::Credentials& owner) {
    if (!target || !directory(*target))
        return -TU_ENOTDIR;
    Path root;
    if (auto error = private_scratch(owner, root))
        return error;
    // The immutable mountpoint confers no authority on its backing. The new
    // write domain starts empty and is never reachable from the caller.
    auto* view = allocate_view(root, {}, mount_nodev | mount_noexec | mount_nosuid);
    if (!view)
        return -TU_ENOMEM;
    view->covered = target;
    long result;
    {
        NamespaceWrite ancestry;
        Write to(destination);
        result = publish_projection(destination, *view, true);
    }
    release(view);
    return result;
}

long project_directory(MountNamespace& source, const Path& directory, MountNamespace& destination,
                       const Path& target, bool writable) {
    if (&source == &destination || !directory.view() || !target.view())
        return -TU_EXDEV;
    // A grant is independent of the runtime's read-only cover. All limits
    // of the source still apply. A projected path never authorizes execution.
    const auto restrictions = mount_restrictions(directory) | mount_noexec | mount_nodev |
                              mount_nosuid | (writable ? 0u : unsigned(mount_readonly));
    auto* view = allocate_view(directory, {}, restrictions);
    if (!view)
        return -TU_ENOMEM;
    view->directory_root = true;
    view->covered = target;
    const auto result = [&]() -> long {
        NamespaceWrite ancestry;
        Read from(source);
        Write to(destination);
        if (!source.topology.beneath(source.topology.root(), directory, true))
            return -TU_EXDEV;
        for (auto* child = source.topology.first(); child; child = child->published_next)
            if (child->covered.view() == directory.view() &&
                source.topology.beneath(directory, child->covered))
                return -TU_EBUSY;
        return publish_projection(destination, *view);
    }();
    release(view);
    return result;
}

long clone_mount_namespace(MountNamespace& source, const Path& root, const Path& cwd,
                           MountNamespace*& result, Path& new_root, Path& new_cwd,
                           uint32_t creator_uid, MountClone mode) {
    const bool restricted = mode == MountClone::readonly_tree;
    const bool subtree = mode == MountClone::subtree || restricted;
    if ((subtree && !root.same_location(cwd)) || result || new_root || new_cwd ||
        &new_root == &new_cwd || !root || !cwd || !directory(*root) || !directory(*cwd))
        return -TU_EINVAL;

    struct CloneEntry {
        Path original;
        ObjectNode lookup;
        size_t parent = 0;
        uint64_t group = 0, master = 0;
        bool shared = false;
        mount_detail::PreparedGroup storage;
    };

    unsigned capacity;
    {
        Read topology(source);
        capacity = source.topology.size();
    }
    if (!capacity)
        return -TU_EXDEV;
    OwnedArray<CloneEntry> entries;
    if (!entries.allocate(capacity))
        return -TU_ENOMEM;
    uint64_t captured_epoch, revision;
    unsigned count = 0, new_groups = 0;
    size_t root_index = SIZE_MAX, cwd_index = SIZE_MAX;
    ObjectIndex captured;
    // The root view can start inside a backing. Only its direct attachment
    // points need a directory ancestry walk. Deeper mounts follow the
    // selected parent by identity, avoiding a walk up every mount chain.
    const auto in_subtree = [&](const MountView& view) {
        if (&view == root.view())
            return true;
        if (!view.covered || !captured.find(view.covered.view()->identity))
            return false;
        return view.covered.view() != root.view() || source.topology.beneath(root, view.covered);
    };
    const auto visible_root = [&] {
        return source.topology.beneath(source.topology.root(), root, true);
    };
    {
        NamespaceRead ancestry;
        Read topology(source);
        if (source.topology.size() > capacity)
            return -TU_EAGAIN;
        captured_epoch = mount_detail::epoch;
        revision = source.topology.revision();
        if (captured_epoch == UINT64_MAX)
            return -TU_ENOSPC;
        if (subtree && !visible_root())
            return -TU_EXDEV;
        for (auto* view = source.topology.first(); view; view = view->published_next) {
            if (subtree && !in_subtree(*view))
                continue;
            auto& entry = entries[count];
            const bool anchor = subtree && view == root.view();
            entry.original = anchor ? root : Path(*view, view->root);
            if (!anchor && view->covered) {
                const auto* parent = captured.find(view->covered.view()->identity);
                if (!parent)
                    debug::panic("mount-namespace", "snapshot lost parent");
                entry.parent = static_cast<CloneEntry*>(parent->object) - entries.data;
            }
            if (!captured.insert(entry.lookup, view->identity, &entry))
                debug::panic("mount-namespace", "duplicate snapshot identity");
            // A worker must never join propagation peers, even transiently
            // between cloning and publication of its isolated mount view.
            entry.group = mode == MountClone::inherit ? view->propagation : 0;
            if (const auto* group = mount_detail::graph.get(entry.group)) {
                entry.shared = group->shared;
                entry.master = group->master;
                if (!entry.shared && entry.master)
                    ++new_groups;
            }
            if (view == root.view())
                root_index = count;
            if (view == cwd.view())
                cwd_index = count;
            ++count;
        }
    }
    if (root_index == SIZE_MAX || cwd_index == SIZE_MAX)
        return -TU_EXDEV;
    Prepared prepared;
    if (const auto error = allocate_namespace(prepared.space, creator_uid))
        return error;
    if (!prepared.views.allocate(count))
        return -TU_ENOMEM;
    for (unsigned i = 0; i < count; ++i) {
        auto& entry = entries[i];
        auto* original = entry.original.view();
        Path covered;
        if (i)
            covered = Path(*prepared.views[entry.parent], original->covered.get());
        auto restrictions = original->restrictions;
        if (restricted)
            restrictions |= mount_readonly | mount_nosuid | mount_nodev | mount_noexec;
        auto* view = allocate_view(entry.original, covered, restrictions);
        if (!view)
            return -TU_ENOMEM;
        view->directory_root = (!i && subtree) || original->directory_root;
        prepared.views[i] = view;
        if (!entry.shared && entry.master && !entry.storage.prepare())
            return -TU_ENOMEM;
    }
#if TUNIX_SELF_TESTS
    mount_namespace_clone_checkpoint(source);
#endif
    {
        NamespaceWrite ancestry;
        Read topology(source);
        if (source.topology.revision() != revision || mount_detail::epoch != captured_epoch)
            return -TU_EAGAIN;
        // A backing rename can change which mounts lie below the directory
        // without advancing either topology counter. Check both inclusion
        // and exclusion before publishing any view.
        if (subtree) {
            if (!visible_root())
                return -TU_EAGAIN;
            for (auto* view = source.topology.first(); view; view = view->published_next)
                if (in_subtree(*view) != bool(captured.find(view->identity)))
                    return -TU_EAGAIN;
        }
        if (!mount_detail::graph.can_create(new_groups))
            return -TU_ENOSPC;
        // Destination is still private. Preallocated, parent-ordered insertions
        // cannot fail after source revalidation unless an invariant was broken.
        // Roll back any unexpected partial publication before unlocking.
        for (unsigned i = 0; i < count; ++i)
            if (auto error = prepared.space->topology.insert(*prepared.views[i])) {
                prepared.retired = prepared.space->topology.drain();
                return error;
            }
        for (unsigned i = 0; i < count; ++i) {
            auto id = entries[i].shared ? entries[i].group : uint64_t(0);
            const bool fresh = !entries[i].shared && entries[i].master;
            if (fresh && entries[i].storage.publish(false, entries[i].master, id))
                debug::panic("mount-namespace", "reserved clone group failed");
            if (id) {
                if (mount_detail::graph.join(id))
                    debug::panic("mount-namespace", "clone group membership failed");
                prepared.views[i]->propagation = id;
                if (fresh)
                    mount_detail::graph.release(id);
            }
        }
        mount_detail::register_space(*prepared.space);
        new_root = Path(*prepared.views[root_index], root.get());
        new_cwd = Path(*prepared.views[cwd_index], cwd.get());
    }
    result = prepared.space;
    prepared.space = nullptr;
    return 0;
}
}
