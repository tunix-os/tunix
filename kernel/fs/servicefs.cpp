#include <kernel/mount_namespace.hpp>
#include <kernel/servicefs.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::servicefs {
namespace {
unsigned instances;
constexpr unsigned instance_limit = 8;

struct Snapshot {
    bool complete = false;
    long result = 0;
    size_t bytes = 0;
    uint8_t* data = nullptr;
};

struct Slot {
    Request request{};
    Snapshot* snapshot = nullptr;
    bool fetched = false;
};
}

struct Instance {
    vfs::Mount mount{}; // First member: mount's final callback owns this allocation.
    vfs::Node nodes[max_nodes]{};
    vfs::Dentry entries[max_nodes]{};
    Entry manifest[max_nodes]{};
    unsigned count = 0;
    void* lifetime = nullptr;
    void (*notify)(void*) = nullptr;
    void (*finalize)(void*) = nullptr;
    vfs::MountBinding binding;
    // Prepaid nonfailing retirement scratch, including independently cloned
    // private attachments. Contains only transient transferred publication pins.
    vfs::MountView* retired_views[vfs::max_retained_mount_views]{};
    thread::Mutex lifecycle;
    SpinLock lock;
    thread::WaitQueue events, completions;
    Slot requests[max_pending]{};
    uint64_t next_id = 0;
    unsigned snapshots = 0, queued = 0, staging_replies = 0;
    bool active = false, retired = false;
};

static_assert(__is_standard_layout(Instance) && __builtin_offsetof(Instance, mount) == 0);

namespace {
Instance& instance(vfs::Node& node) {
    return *reinterpret_cast<Instance*>(node.mount);
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

long lookup(vfs::Dentry& directory, const char* name, vfs::Path& output) {
    auto& state = instance(*directory.node);
    if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
        return -TU_EIO;
    for (unsigned i = 1; i < state.count; ++i)
        if (state.entries[i].parent == &directory && equal(name, state.entries[i].name)) {
            output = vfs::Path(&state.entries[i]);
            return 0;
        }
    return -TU_ENOENT;
}

long entry(vfs::File& file, int64_t cookie, tunix_dirent& output) {
    auto& state = instance(*file.node);
    if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
        return -TU_EIO;
    if (cookie < 0)
        return -TU_EINVAL;
    auto remaining = cookie;
    vfs::Dentry* selected = nullptr;
    const char* name = nullptr;
    if (remaining < 2) {
        selected = remaining ? file.entry->parent : file.entry.get();
        if (remaining && state.mount.root == file.entry.get() && state.mount.attached &&
            state.mount.covered)
            selected = state.mount.covered->parent;
        name = remaining ? ".." : ".";
    } else {
        remaining -= 2;
        for (unsigned i = 1; i < state.count; ++i)
            if (state.entries[i].parent == file.entry.get() && !remaining--) {
                selected = &state.entries[i];
                name = selected->name;
                break;
            }
    }
    if (!selected)
        return 0;
    output = {};
    output.d_ino = selected->node->inode;
    output.d_off = cookie + 1;
    output.d_reclen = sizeof(output);
    output.d_type = (selected->node->mode & TU_S_IFMT) >> 12;
    for (unsigned i = 0; name[i]; ++i)
        output.d_name[i] = name[i];
    return 1;
}

const vfs::Filesystem filesystem{"servicefs", lookup, entry, true, false};

long prepare(vfs::File& file, unsigned, const security::Credentials& credentials) {
    auto& state = instance(*file.node);
    {
        LockedIrq guard(state.lock);
        if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
            return -TU_EIO;
        if (state.snapshots == max_snapshots)
            return -TU_EAGAIN;
        ++state.snapshots;
    }
    auto* storage = memory::allocate(sizeof(Snapshot), alignof(Snapshot));
    auto* snapshot = storage ? new (storage) Snapshot : nullptr;
    if (!snapshot) {
        LockedIrq guard(state.lock);
        --state.snapshots;
        return -TU_ENOMEM;
    }
    file.context = snapshot;
    Slot* slot = nullptr;
    {
        LockedIrq guard(state.lock);
        if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
            return -TU_EIO;
        if (state.next_id == UINT64_MAX)
            return -TU_EOVERFLOW;
        for (auto& candidate : state.requests)
            if (!candidate.snapshot) {
                slot = &candidate;
                break;
            }
        if (!slot)
            return -TU_EAGAIN;
        slot->request = {++state.next_id, unsigned(file.node->device), credentials};
        slot->snapshot = snapshot;
        __atomic_add_fetch(&state.queued, 1u, __ATOMIC_RELEASE);
    }
    state.events.wake_one();
    if (state.notify) state.notify(state.lifetime);
    const auto done = [](void* pointer) {
        return __atomic_load_n(&static_cast<Snapshot*>(pointer)->complete, __ATOMIC_ACQUIRE);
    };
    const auto waited = state.completions.wait(done, snapshot, clock::now() + 5000000000ull, true);
    long result;
    {
        LockedIrq guard(state.lock);
        result = snapshot->complete                          ? snapshot->result
                 : waited == thread::WaitResult::interrupted ? -TU_EINTR
                                                             : -TU_EIO;
        if (!slot->fetched)
            __atomic_sub_fetch(&state.queued, 1u, __ATOMIC_RELEASE);
        *slot = {};
    }
    // A late reply cannot find this identity, even if the slot is immediately
    // reused. File release owns snapshot cleanup on every preparation failure.
    return result;
}

long read_at(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset) {
    const auto& snapshot = *static_cast<const Snapshot*>(file.context);
    const auto n = offset >= snapshot.bytes          ? 0
                   : bytes < snapshot.bytes - offset ? bytes
                                                     : snapshot.bytes - offset;
    return !n || transfer.out(transfer.context, 0, snapshot.data + offset, n) ? long(n)
                                                                              : -TU_EFAULT;
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const auto result = read_at(file, transfer, bytes, uint64_t(position));
    vfs::position_end(file, result > 0 ? position + result : position);
    return result;
}

void close(vfs::File& file) {
    if (!file.context)
        return;
    memory::deallocate(static_cast<Snapshot*>(file.context)->data);
    memory::deallocate(file.context);
    LockedIrq guard(instance(*file.node).lock);
    --instance(*file.node).snapshots;
}

constexpr vfs::Operations files = [] {
    vfs::Operations result{read, nullptr, nullptr, close};
    result.stat = [](vfs::File& file, tunix_stat& output) {
        vfs::stat(*file.node, output);
        output.st_size = static_cast<Snapshot*>(file.context)->bytes;
    };
    result.read_at = read_at;
    result.open_unlocked = prepare;
    return result;
}();
constexpr vfs::Operations directories{};
}

Instance* create(const Entry* manifest, unsigned count, uint64_t device) {
    if (!manifest || !count || count > max_nodes || manifest[0].key || manifest[0].parent)
        return nullptr;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = manifest[i];
        if (i && (entry.parent >= i || manifest[entry.parent].key))
            return nullptr;
        unsigned n = 0;
        for (; n < sizeof(entry.name) && entry.name[n]; ++n)
            if (entry.name[n] == '/' || uint8_t(entry.name[n]) < 32)
                return nullptr;
        if (!n || n == sizeof(entry.name) || equal(entry.name, ".") || equal(entry.name, ".."))
            return nullptr;
        for (unsigned j = 1; j < i; ++j)
            if (manifest[j].parent == entry.parent && equal(manifest[j].name, entry.name))
                return nullptr;
    }
    auto used = __atomic_load_n(&instances, __ATOMIC_ACQUIRE);
    do {
        if (used == instance_limit)
            return nullptr;
    } while (!__atomic_compare_exchange_n(&instances, &used, used + 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    auto* storage = memory::allocate(sizeof(Instance), alignof(Instance));
    if (!storage) {
        __atomic_sub_fetch(&instances, 1u, __ATOMIC_RELEASE);
        return nullptr;
    }
    auto* state = new (storage) Instance;
    state->count = count;
    state->mount.device = device;
    state->mount.attached = false;
    state->mount.filesystem = &filesystem;
    state->mount.root = &state->entries[0];
    state->mount.destroy = [](vfs::Mount* mount) {
        auto* state = reinterpret_cast<Instance*>(mount);
        auto finalize = state->finalize;
        auto* lifetime = state->lifetime;
        state->~Instance();
        memory::deallocate(state);
        __atomic_sub_fetch(&instances, 1u, __ATOMIC_RELEASE);
        if (finalize) finalize(lifetime);
    };
    for (unsigned i = 0; i < count; ++i) {
        state->manifest[i] = manifest[i];
        auto& node = state->nodes[i];
        node = {&state->mount,
                i + 1,
                uint32_t(manifest[i].key ? TU_S_IFREG | 0444 : TU_S_IFDIR | 0555),
                manifest[i].key,
                nullptr,
                0,
                manifest[i].key ? &files : &directories};
        node.destroy = [](vfs::Node*) {};
        vfs::retain(state->mount);
        auto& entry = state->entries[i];
        entry = {state->manifest[i].name, &state->entries[manifest[i].parent], &node};
        entry.destroy = [](vfs::Dentry*) {};
        if (i)
            vfs::retain(*entry.parent);
    }
    return state;
}

void configure(Instance& state, void* lifetime, void (*wake)(void*), void (*finalize)(void*)) {
    if (state.active || state.retired || state.lifetime)
        debug::panic("servicefs", "late provider configuration");
    state.lifetime = lifetime;
    state.notify = wake;
    state.finalize = finalize;
}

bool owns_root(Instance& state, const vfs::Path& path) {
    return path && path.get() == &state.entries[0] && path->node->mount == &state.mount;
}

bool attached(Instance& state) {
    return vfs::namespace_has_backing(state.mount);
}

void retain(Instance& state) {
    vfs::retain(state.mount);
}

void release(Instance* state) {
    if (state)
        vfs::release(&state->mount);
}

unsigned retained_instances() {
    return __atomic_load_n(&instances, __ATOMIC_ACQUIRE);
}

long publish(Instance& state, const vfs::Path& covered) {
    if (!state.lifecycle.lock())
        return -TU_EINTR;
    long error = -TU_EBUSY;
    if (!state.retired && !__atomic_load_n(&state.active, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&state.active, true, __ATOMIC_RELEASE);
        error = state.binding.attach(covered, vfs::Path(&state.entries[0]));
        if (error)
            __atomic_store_n(&state.active, false, __ATOMIC_RELEASE);
    }
    state.lifecycle.unlock();
    return error;
}

long publish(Instance& state, vfs::MountNamespace& space, const vfs::Path& covered) {
    if (!state.lifecycle.lock())
        return -TU_EINTR;
    long error = -TU_EBUSY;
    if (!state.retired && !__atomic_load_n(&state.active, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&state.active, true, __ATOMIC_RELEASE);
        vfs::Path attachment;
        error = vfs::namespace_attach(space, covered, vfs::Path(&state.entries[0]), attachment,
                    vfs::mount_readonly | vfs::mount_nosuid | vfs::mount_noexec | vfs::mount_nodev);
        if (error)
            __atomic_store_n(&state.active, false, __ATOMIC_RELEASE);
    }
    state.lifecycle.unlock();
    return error;
}

void retire(Instance& state) {
    if (!state.lifecycle.lock())
        debug::panic("servicefs", "retirement lock failure");
    if (!state.retired) {
        {
            LockedIrq guard(state.lock);
            __atomic_store_n(&state.active, false, __ATOMIC_RELEASE);
            for (auto& slot : state.requests)
                if (slot.snapshot && !slot.snapshot->complete) {
                    slot.snapshot->result = -TU_EIO;
                    __atomic_store_n(&slot.snapshot->complete, true, __ATOMIC_RELEASE);
                }
        }
        state.events.wake_all();
        state.completions.wake_all();
        // Also catch a legacy boot attachment imported into scoped topology.
        vfs::namespace_retire_backing(state.mount, state.retired_views);
        state.binding.detach();
        state.retired = true;
        for (unsigned i = state.count; i; --i)
            vfs::release(&state.entries[i - 1]);
    }
    state.lifecycle.unlock();
}

long fetch(Instance& state, Request& output, uint64_t deadline) {
    for (;;) {
        {
            LockedIrq guard(state.lock);
            if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
                return -TU_EIO;
            for (auto& slot : state.requests)
                if (slot.snapshot && !slot.fetched && !slot.snapshot->complete) {
                    slot.fetched = true;
                    __atomic_sub_fetch(&state.queued, 1u, __ATOMIC_RELEASE);
                    output = slot.request;
                    return 0;
                }
        }
        const auto ready = [](void* pointer) {
            auto& state = *static_cast<Instance*>(pointer);
            return !__atomic_load_n(&state.active, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&state.queued, __ATOMIC_ACQUIRE);
        };
        const auto waited = state.events.wait(ready, &state, deadline, true);
        if (waited != thread::WaitResult::ready)
            return waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
}

bool requeue(Instance& state, uint64_t id) {
    bool found = false;
    {
        LockedIrq guard(state.lock);
        if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
            return false;
        for (auto& slot : state.requests)
            if (slot.snapshot && slot.fetched && !slot.snapshot->complete &&
                slot.request.id == id) {
                slot.fetched = false;
                __atomic_add_fetch(&state.queued, 1u, __ATOMIC_RELEASE);
                found = true;
                break;
            }
    }
    if (found) {
        state.events.wake_one();
        if (state.notify)
            state.notify(state.lifetime);
    }
    return found;
}

long reply(Instance& state, uint64_t id, const void* bytes, size_t size, long error) {
    if (size > max_bytes || (size && !bytes) || error > 0 || error < -4095 || (error && size))
        return -TU_EINVAL;
    const auto find = [&]() -> Slot* {
        for (auto& slot : state.requests)
            if (slot.snapshot && slot.fetched && !slot.snapshot->complete && slot.request.id == id)
                return &slot;
        return nullptr;
    };
    {
        LockedIrq guard(state.lock);
        if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
            return -TU_EIO;
        if (!find())
            return -TU_EINVAL;
        if (state.staging_replies == max_pending)
            return -TU_EAGAIN;
        ++state.staging_replies;
    }
    // Allocate/copy outside the broker lock. Cancellation may retire the request
    // meanwhile, so do not carry a slot or snapshot pointer across this work.
    auto* data = size ? static_cast<uint8_t*>(memory::allocate(size, alignof(uint64_t))) : nullptr;
    if (data)
        __builtin_memcpy(data, bytes, size);
    long result = 0;
    {
        LockedIrq guard(state.lock);
        --state.staging_replies;
        auto* found = find();
        if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
            result = -TU_EIO;
        else if (!found)
            result = -TU_EINVAL;
        else if (size && !data)
            result = -TU_ENOMEM;
        else {
            auto& snapshot = *found->snapshot;
            snapshot.data = data;
            data = nullptr;
            snapshot.bytes = size;
            snapshot.result = error;
            __atomic_store_n(&snapshot.complete, true, __ATOMIC_RELEASE);
        }
    }
    memory::deallocate(data);
    state.completions.wake_all();
    return result;
}
}
