#include <kernel/mount_namespace.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::vfs {
#if TUNIX_SELF_TESTS
// Test-controlled preparation barrier; absent from production kernels.
void mount_namespace_clone_checkpoint(MountNamespace&);
#endif
struct MountNamespace {
    unsigned references = 1;
    uint64_t identity = 0;
    thread::RwLock lock;
    MountTopology topology;
};

namespace {
unsigned namespace_count, view_count;
uint64_t next_namespace = 1, next_view = 1;
MountNamespace* boot_space;

bool charge(unsigned& count, unsigned limit) {
    auto old = __atomic_load_n(&count, __ATOMIC_RELAXED);
    do {
        if (old == limit)
            return false;
    } while (!__atomic_compare_exchange_n(&count, &old, old + 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    return true;
}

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

MountNamespace* allocate_namespace() {
    if (!charge(namespace_count, max_mount_namespaces))
        return nullptr;
    auto* storage = memory::allocate(sizeof(MountNamespace), alignof(MountNamespace));
    auto id = identity(next_namespace);
    if (!storage || !id) {
        memory::deallocate(storage);
        __atomic_sub_fetch(&namespace_count, 1u, __ATOMIC_RELEASE);
        return nullptr;
    }
    auto* space = new (storage) MountNamespace{};
    space->identity = id;
    return space;
}

MountView* allocate_view(const Path& root, const Path& covered, unsigned restrictions = 0) {
    if (!charge(view_count, max_retained_mount_views))
        return nullptr;
    auto* storage = memory::allocate(sizeof(MountView), alignof(MountView));
    const auto id = identity(next_view);
    if (!storage || !id) {
        memory::deallocate(storage);
        __atomic_sub_fetch(&view_count, 1u, __ATOMIC_RELEASE);
        return nullptr;
    }
    auto* view = new (storage) MountView{};
    view->identity = id;
    view->restrictions = restrictions | (covered.view() ? covered.view()->restrictions : 0);
    view->root = root.get();
    view->backing = root->node->mount;
    retain(*view->root);
    view->covered = covered;
    view->destroy = [](MountView* value) {
        value->~MountView();
        memory::deallocate(value);
        __atomic_sub_fetch(&view_count, 1u, __ATOMIC_RELEASE);
    };
    return view;
}

bool backing_root(const Path& root) {
    return root && directory(*root) && root.get() == root->node->mount->root;
}

// Preparation pins are independent from publication pins. Drop them after
// releasing all topology locks, on both successful commit and rollback.
struct Prepared {
    MountNamespace* space = nullptr;
    MountView* views[MountTopology::capacity]{};
    MountView* retired[MountTopology::capacity]{};
    unsigned retired_count = 0;

    ~Prepared() {
        release(space);
        for (unsigned i = 0; i < retired_count; ++i)
            release(retired[i]);
        for (auto* view : views)
            release(view);
    }
};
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
    MountView* retired[MountTopology::capacity]{};
    unsigned count;
    {
        NamespaceWrite ancestry;
        Write topology(*space);
        count = space->topology.drain(retired);
    }
    for (unsigned i = 0; i < count; ++i)
        release(retired[i]);
    space->~MountNamespace();
    memory::deallocate(space);
    __atomic_sub_fetch(&namespace_count, 1u, __ATOMIC_RELEASE);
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

uint64_t namespace_identity(const MountNamespace& space) {
    return space.identity;
}

MountNamespaceUsage mount_namespace_usage() {
    return {__atomic_load_n(&namespace_count, __ATOMIC_ACQUIRE),
            __atomic_load_n(&view_count, __ATOMIC_ACQUIRE)};
}

MountNamespace* boot_mount_namespace() {
    return __atomic_load_n(&boot_space, __ATOMIC_ACQUIRE);
}

long initialize_boot_namespace() {
    if (boot_mount_namespace())
        return -TU_EBUSY;
    BootMount mounts[MountTopology::capacity];
    unsigned count = 0;
    if (auto error = boot_mount_snapshot(mounts, MountTopology::capacity, count))
        return error;
    Prepared prepared;
    prepared.space = allocate_namespace();
    if (!prepared.space)
        return -TU_ENOMEM;
    unsigned order[MountTopology::capacity]{};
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
            prepared.views[i] = allocate_view(mounts[i].root, covered);
            if (!prepared.views[i])
                return -TU_ENOMEM;
            order[built++] = i;
        }
        if (before == built)
            return -TU_EXDEV;
    }
    {
        NamespaceWrite ancestry;
        for (unsigned i = 0; i < count; ++i)
            if (auto error = prepared.space->topology.insert(*prepared.views[order[i]])) {
                prepared.retired_count = prepared.space->topology.drain(prepared.retired);
                return error;
            }
    }
    __atomic_store_n(&boot_space, prepared.space, __ATOMIC_RELEASE);
    prepared.space = nullptr;
    return 0;
}

long create_mount_namespace(const Path& root, MountNamespace*& result, unsigned restrictions) {
    if ((restrictions & ~mount_restriction_mask) || result || !backing_root(root))
        return -TU_EINVAL;
    Prepared prepared;
    prepared.space = allocate_namespace();
    if (!prepared.space)
        return -TU_ENOMEM;
    prepared.views[0] =
        allocate_view(root, {}, restrictions | (root.view() ? root.view()->restrictions : 0));
    if (!prepared.views[0])
        return -TU_ENOMEM;
    {
        NamespaceWrite ancestry;
        if (auto error = prepared.space->topology.insert(*prepared.views[0]))
            return error;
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
                      unsigned restrictions) {
    if ((restrictions & ~mount_restriction_mask) || result || !covered || !backing_root(root))
        return -TU_EINVAL;
    if (!root->node->mount->filesystem->mountable || !covered->node->mount->filesystem->mountpoints)
        return -TU_ENOTSUP;
    Prepared prepared;
    auto* view = prepared.views[0] = allocate_view(root, covered, restrictions);
    if (!view)
        return -TU_ENOMEM;
    {
        NamespaceWrite ancestry;
        Write topology(space);
        if (auto error = space.topology.insert(*view))
            return error;
        result = Path(*view, view->root);
    }
    return 0;
}

long namespace_detach(MountNamespace& space, const Path& attachment) {
    if (!attachment || !attachment.view() || attachment.get() != attachment.view()->root)
        return -TU_EINVAL;
    MountView* retired = nullptr;
    {
        NamespaceWrite ancestry;
        Write topology(space);
        if (!space.topology.contains(attachment.view()))
            return -TU_EXDEV;
        if (!attachment.view()->covered)
            return -TU_EBUSY; // A namespace always retains its root until final release.
        if (auto error = space.topology.remove(*attachment.view(), retired))
            return error;
    }
    release(retired);
    return 0;
}

long namespace_resolve(MountNamespace& space, const Path& base, const char* name, Path& result,
                       const security::Credentials* credentials, bool confined, bool follow_final) {
    NamespaceRead ancestry;
    Read topology(space);
    return resolve_scoped_locked(space.topology, base, name, result, credentials, confined,
                                 follow_final);
}

long namespace_path(MountNamespace& space, const Path& path, char* output, size_t capacity) {
    NamespaceRead ancestry;
    Read topology(space);
    return path_scoped_locked(space.topology, path, output, capacity);
}

long clone_mount_namespace(MountNamespace& source, const Path& root, const Path& cwd,
                           MountNamespace*& result, Path& new_root, Path& new_cwd) {
    if (result || new_root || new_cwd || &new_root == &new_cwd || !root || !cwd ||
        !directory(*root) || !directory(*cwd))
        return -TU_EINVAL;
    TopologySnapshot snapshot;
    unsigned root_index = MountTopology::capacity, cwd_index = MountTopology::capacity;
    {
        NamespaceRead ancestry;
        Read topology(source);
        if (auto error = source.topology.capture(snapshot))
            return error;
        for (unsigned i = 0; i < snapshot.count; ++i) {
            if (snapshot.views[i] == root.view())
                root_index = i;
            if (snapshot.views[i] == cwd.view())
                cwd_index = i;
        }
    }
    if (root_index == MountTopology::capacity || cwd_index == MountTopology::capacity)
        return -TU_EXDEV;
    Prepared prepared;
    prepared.space = allocate_namespace();
    if (!prepared.space)
        return -TU_ENOMEM;
    for (unsigned i = 0; i < snapshot.count; ++i) {
        auto* original = snapshot.views[i];
        Path covered;
        if (original->covered) {
            unsigned parent = 0;
            while (parent < i && snapshot.views[parent] != original->covered.view())
                ++parent;
            if (parent == i)
                debug::panic("mount-namespace", "snapshot lost parent");
            covered = Path(*prepared.views[parent], original->covered.get());
        }
        prepared.views[i] = allocate_view(Path(original->root), covered, original->restrictions);
        if (!prepared.views[i])
            return -TU_ENOMEM;
    }
#if TUNIX_SELF_TESTS
    mount_namespace_clone_checkpoint(source);
#endif
    {
        NamespaceWrite ancestry;
        Read topology(source);
        if (source.topology.revision() != snapshot.revision)
            return -TU_EAGAIN;
        // Destination is still private. Preallocated, parent-ordered insertions
        // cannot fail after source revalidation unless an invariant was broken.
        // Roll back any unexpected partial publication before unlocking.
        for (unsigned i = 0; i < snapshot.count; ++i)
            if (auto error = prepared.space->topology.insert(*prepared.views[i])) {
                prepared.retired_count = prepared.space->topology.drain(prepared.retired);
                return error;
            }
        new_root = Path(*prepared.views[root_index], root.get());
        new_cwd = Path(*prepared.views[cwd_index], cwd.get());
    }
    result = prepared.space;
    prepared.space = nullptr;
    return 0;
}
}
