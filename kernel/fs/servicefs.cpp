// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/mount_namespace.hpp>
#include <kernel/servicefs.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::servicefs {
namespace {
unsigned instances;

bool charge_metadata(task_resource::Ticket& charge, size_t bytes) {
    return task_resource::reserve(charge, task_resource::Kind::metadata,
                                  task_resource::Origin::user, bytes) == task_resource::Error::none;
}

struct Snapshot {
    task_resource::Ticket charge, payload_charge;
    bool complete = false;
    long result = 0;
    size_t bytes = 0;
    uint8_t* data = nullptr;
};

struct Slot {
    ObjectNode identity, pending;
    Request request{};
    Snapshot& snapshot;
    thread::WaitQueue completion;
    bool fetched = false, indexed = false;

    explicit Slot(Snapshot& value) : snapshot(value) {}
};

struct ManifestNode {
    vfs::Node node{};
    vfs::Dentry entry{};
    char name[sizeof(Entry::name)]{};
};
}

struct Instance {
    vfs::Mount mount{}; // First member: mount's final callback owns this allocation.
    task_resource::Ticket charge;
    OwnedArray<ManifestNode> manifest;
    void* lifetime = nullptr;
    void (*notify)(void*) = nullptr;
    void (*publication)(void*, bool) = nullptr;
    void (*finalize)(void*) = nullptr;
    vfs::MountBinding binding;
    thread::Mutex lifecycle;
    SpinLock lock;
    thread::WaitQueue events;
    ObjectIndex requests, pending;
    uint64_t next_id = 0;
    bool queued = false;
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

bool active(const Instance& state) {
    return __atomic_load_n(&state.active, __ATOMIC_ACQUIRE);
}

void update_pending(Instance& state) {
    __atomic_store_n(&state.queued, state.pending.count() != 0, __ATOMIC_RELEASE);
}

Slot* fetched(Instance& state, uint64_t id) {
    auto* node = state.requests.find(id);
    auto* slot = node ? static_cast<Slot*>(node->object) : nullptr;
    return slot && slot->fetched && !slot->snapshot.complete ? slot : nullptr;
}

void unlink(Instance& state, Slot& slot) {
    if (!slot.indexed)
        return;
    if (!slot.fetched) {
        state.pending.remove(slot.pending);
        update_pending(state);
    }
    state.requests.remove(slot.identity);
    slot.indexed = false;
}

// The caller reacquires state.lock before its request frame can disappear.
void finish(Instance& state, Slot& slot, long result) {
    unlink(state, slot);
    slot.snapshot.result = result;
    __atomic_store_n(&slot.snapshot.complete, true, __ATOMIC_RELEASE);
    slot.completion.wake_one();
}

long lookup(vfs::Dentry& directory, const char* name, vfs::Path& output) {
    auto& state = instance(*directory.node);
    if (!__atomic_load_n(&state.active, __ATOMIC_ACQUIRE))
        return -TU_EIO;
    for (size_t i = 1; i < state.manifest.size; ++i)
        if (auto& child = state.manifest[i].entry;
            child.parent == &directory && equal(name, child.name)) {
            output = vfs::Path(&child);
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
        for (size_t i = 1; i < state.manifest.size; ++i)
            if (auto& child = state.manifest[i].entry;
                child.parent == file.entry.get() && !remaining--) {
                selected = &child;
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
    if (!active(state))
        return -TU_EIO;
    task_resource::Ticket charge;
    if (!charge_metadata(charge, sizeof(Snapshot)))
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(Snapshot), alignof(Snapshot));
    if (!storage)
        return -TU_ENOMEM;
    auto* snapshot = new (storage) Snapshot;
    snapshot->charge = static_cast<task_resource::Ticket&&>(charge);
    file.context = snapshot;
    // The caller owns the request until the open returns. Provider messages
    // carry its immutable identity and never gain a pointer to the caller.
    Slot slot(*snapshot);
    {
        LockedIrq guard(state.lock);
        if (!active(state))
            return -TU_EIO;
        if (state.next_id == UINT64_MAX)
            return -TU_EOVERFLOW;
        const auto id = ++state.next_id;
        slot.request = {id, unsigned(file.node->device), credentials};
        state.requests.insert(slot.identity, id, &slot);
        state.pending.insert(slot.pending, id, &slot);
        slot.indexed = true;
        update_pending(state);
    }
    state.events.wake_one();
    if (state.notify)
        state.notify(state.lifetime);
    const auto done = [](void* pointer) {
        return __atomic_load_n(&static_cast<const Snapshot*>(pointer)->complete, __ATOMIC_ACQUIRE);
    };
    const auto waited = slot.completion.wait(done, snapshot, clock::now() + 5000000000ull, true);
    long result;
    {
        LockedIrq guard(state.lock);
        result = snapshot->complete                          ? snapshot->result
                 : waited == thread::WaitResult::interrupted ? -TU_EINTR
                                                             : -TU_EIO;
        unlink(state, slot);
    }
    // File release owns snapshot cleanup on every preparation failure.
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
    auto* snapshot = static_cast<Snapshot*>(file.context);
    memory::deallocate(snapshot->data);
    snapshot->~Snapshot();
    memory::deallocate(snapshot);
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
    if (!manifest || !count || count > (SIZE_MAX - sizeof(Instance)) / sizeof(ManifestNode) ||
        manifest[0].key || manifest[0].parent)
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
    task_resource::Ticket charge;
    if (!charge_metadata(charge, sizeof(Instance) + size_t(count) * sizeof(ManifestNode)))
        return nullptr;
    auto* storage = memory::allocate(sizeof(Instance), alignof(Instance));
    if (!storage)
        return nullptr;
    auto* state = new (storage) Instance;
    if (!state->manifest.allocate(count)) {
        state->~Instance();
        memory::deallocate(state);
        return nullptr;
    }
    __atomic_add_fetch(&instances, 1u, __ATOMIC_RELEASE);
    state->charge = static_cast<task_resource::Ticket&&>(charge);
    state->mount.device = device;
    state->mount.attached = false;
    state->mount.filesystem = &filesystem;
    state->mount.root = &state->manifest[0].entry;
    state->mount.destroy = [](vfs::Mount* mount) {
        auto* state = reinterpret_cast<Instance*>(mount);
        auto finalize = state->finalize;
        auto* lifetime = state->lifetime;
        state->~Instance();
        memory::deallocate(state);
        __atomic_sub_fetch(&instances, 1u, __ATOMIC_RELEASE);
        if (finalize)
            finalize(lifetime);
    };
    for (unsigned i = 0; i < count; ++i) {
        auto& record = state->manifest[i];
        __builtin_memcpy(record.name, manifest[i].name, sizeof(record.name));
        auto& node = record.node;
        node = {&state->mount,
                i + 1,
                uint32_t(manifest[i].key ? TU_S_IFREG | 0444 : TU_S_IFDIR | 0555),
                manifest[i].key,
                nullptr,
                0,
                manifest[i].key ? &files : &directories};
        node.destroy = [](vfs::Node*) {};
        vfs::retain(state->mount);
        auto& entry = record.entry;
        entry = {record.name, &state->manifest[manifest[i].parent].entry, &node};
        entry.destroy = [](vfs::Dentry*) {};
        if (i)
            vfs::retain(*entry.parent);
    }
    return state;
}

void configure(Instance& state, void* lifetime, void (*wake)(void*),
               void (*publication)(void*, bool), void (*finalize)(void*)) {
    if (state.active || state.retired || state.lifetime)
        debug::panic("servicefs", "late provider configuration");
    state.lifetime = lifetime;
    state.notify = wake;
    state.publication = publication;
    state.finalize = finalize;
    if (publication)
        state.mount.publication_changed = [](vfs::Mount& mount) {
            auto& state = reinterpret_cast<Instance&>(mount);
            state.publication(state.lifetime, mount.published_views != 0);
        };
}

bool owns_root(const vfs::Path& path, void (*publication)(void*, bool)) {
    if (!path || path->node->mount->filesystem != &filesystem)
        return false;
    auto& state = instance(*path->node);
    return path.get() == state.mount.root && state.publication == publication && active(state);
}

bool has_pending(const Instance& state) {
    return __atomic_load_n(&state.queued, __ATOMIC_ACQUIRE);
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
        error = state.binding.attach(covered, vfs::Path(state.mount.root));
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
        error = vfs::namespace_attach(space, covered, vfs::Path(state.mount.root), attachment,
                                      vfs::mount_readonly | vfs::mount_nosuid | vfs::mount_noexec |
                                          vfs::mount_nodev);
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
        }
        state.events.wake_all();
        // Close admission before draining. Each wake holds the IRQ lock for
        // one request, even when a provider retires under a large open burst.
        for (;;) {
            LockedIrq guard(state.lock);
            auto* node = state.requests.lower_bound(0);
            if (!node)
                break;
            finish(state, *static_cast<Slot*>(node->object), -TU_EIO);
        }
        // Also catch a legacy boot attachment imported into scoped topology.
        vfs::namespace_retire_backing(state.mount);
        state.binding.detach();
        state.retired = true;
        for (size_t i = state.manifest.size; i; --i)
            vfs::release(&state.manifest[i - 1].entry);
    }
    state.lifecycle.unlock();
}

long fetch(Instance& state, Request& output, uint64_t deadline) {
    for (;;) {
        {
            LockedIrq guard(state.lock);
            if (!active(state))
                return -TU_EIO;
            if (auto* node = state.pending.lower_bound(0)) {
                auto& slot = *static_cast<Slot*>(node->object);
                state.pending.remove(*node);
                update_pending(state);
                slot.fetched = true;
                output = slot.request;
                return 0;
            }
        }
        const auto ready = [](void* pointer) {
            auto& state = *static_cast<Instance*>(pointer);
            return !active(state) || __atomic_load_n(&state.queued, __ATOMIC_ACQUIRE);
        };
        const auto waited = state.events.wait(ready, &state, deadline, true);
        if (waited != thread::WaitResult::ready)
            return waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
}

bool requeue(Instance& state, uint64_t id) {
    {
        LockedIrq guard(state.lock);
        auto* slot = active(state) ? fetched(state, id) : nullptr;
        if (!slot)
            return false;
        slot->fetched = false;
        state.pending.insert(slot->pending, id, slot);
        update_pending(state);
    }
    state.events.wake_one();
    if (state.notify)
        state.notify(state.lifetime);
    return true;
}

long reply(Instance& state, uint64_t id, vfs::Transfer& transfer, size_t size, long error) {
    if (size > PTRDIFF_MAX || (size && !transfer.in) || error > 0 || error < -4095 ||
        (error && size))
        return -TU_EINVAL;
    {
        LockedIrq guard(state.lock);
        if (!active(state))
            return -TU_EIO;
        if (!fetched(state, id))
            return -TU_EINVAL;
    }
    // Cancellation can retire the request while the reply is copied. Carry
    // only the identity and transfer the byte reservation with the payload.
    task_resource::Ticket charge;
    if (size && !charge_metadata(charge, size))
        return -TU_ENOMEM;
    auto* data = size ? static_cast<uint8_t*>(memory::allocate(size, alignof(uint64_t))) : nullptr;
    if (size && !data)
        return -TU_ENOMEM;
    if (size && !transfer.in(transfer.context, 0, data, size)) {
        memory::deallocate(data);
        return -TU_EFAULT;
    }
    long result = 0;
    {
        LockedIrq guard(state.lock);
        auto* found = fetched(state, id);
        if (!active(state))
            result = -TU_EIO;
        else if (!found)
            result = -TU_EINVAL;
        else {
            auto& snapshot = found->snapshot;
            snapshot.payload_charge = static_cast<task_resource::Ticket&&>(charge);
            snapshot.data = data;
            data = nullptr;
            snapshot.bytes = size;
            finish(state, *found, error);
        }
    }
    memory::deallocate(data);
    return result;
}

long reply(Instance& state, uint64_t id, const void* bytes, size_t size, long error) {
    if (size && !bytes)
        return -TU_EINVAL;
    vfs::Transfer transfer{const_cast<void*>(bytes), nullptr,
                           [](void* from, size_t, void* out, size_t length) {
                               __builtin_memcpy(out, from, length);
                               return true;
                           }};
    return reply(state, id, transfer, size, error);
}
}
