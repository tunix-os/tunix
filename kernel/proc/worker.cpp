// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "worker.hpp"
#include "exec_arguments.hpp"
#include "user_internal.hpp"
#include <kernel/heap.hpp>
#include <new>

namespace kernel::ipc {
static constinit Namespace initial;

Namespace& current_namespace() {
    auto* domain = user::current_task()->process->domain;
    return domain ? domain->names : initial;
}
}

namespace kernel::user::confinement {
namespace {
constexpr uint64_t library_rights = TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_MAP_READ;

struct Source {
    task_resource::Ticket charge;
    ipc::IpcName name;
    ObjectNode by_file;
    vfs::Descriptor slot;

    ~Source() {
        vfs::drop_transfer(slot);
    }
};

template <class T> T* allocate(size_t extra = 0) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(T) + extra) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(T) + extra, alignof(T));
    if (!storage)
        return nullptr;
    auto* result = new (storage) T;
    result->charge = static_cast<task_resource::Ticket&&>(charge);
    result->charge.commit();
    return result;
}

template <class T> void release(T* object) {
    object->charge.retire();
    object->~T();
    memory::deallocate(object);
}

long path(Process& parent, uintptr_t pointer, Arguments& name) {
    if (auto error = name.append_user(*parent.space, pointer))
        return error == -TU_E2BIG ? -TU_ENAMETOOLONG : error;
    return name.used > 1 && name.data[0] == '/' ? 0 : -TU_EINVAL;
}
}

// Immutable, prepared before the first task. Hold open slots as well as
// references. A rename, close or FD reuse in the broker cannot change the
// bytes available to the worker's loader. A second index makes map admission
// logarithmic even in a large dependency graph with multiple aliases.
struct Sources {
    task_resource::Ticket charge;
    ipc::IpcNames paths;
    ObjectIndex files;

    ~Sources() {
        while (auto* source = static_cast<Source*>(paths.take_first())) {
            if (source->by_file.object)
                files.remove(source->by_file);
            release(source);
        }
    }

    long add(Process& parent, const tunix_worker_library& input) {
        if (input.reserved)
            return -TU_EINVAL;
        Arguments name(TU_PATH_MAX + sizeof(uintptr_t));
        if (auto error = path(parent, uintptr_t(input.path), name))
            return error;
        const auto length = name.used - 1;
        const auto key = ipc::IpcNames::key(name.data, length);
        if (paths.find(key, name.data, length))
            return -TU_EEXIST;
        auto* entry = allocate<Source>(name.used);
        if (!entry)
            return -TU_ENOMEM;
        if (auto error = vfs::get_transfer(*parent.files, input.source, entry->slot)) {
            release(entry);
            return error;
        }
        auto& file = *entry->slot.file;
        if (!vfs::file_image(file) || (library_rights & ~entry->slot.rights) ||
            !admitted(parent, file)) {
            release(entry);
            return -TU_EPERM;
        }
        auto* text = reinterpret_cast<char*>(entry + 1);
        __builtin_memcpy(text, name.data, name.used);
        entry->name.text = text;
        entry->name.length = length;
        entry->name.owner = entry;
        paths.insert(entry->name, key);
        if (!files.find(uintptr_t(&file)))
            files.insert(entry->by_file, uintptr_t(&file), entry);
        return 0;
    }
};

bool admitted(const Process& p, const vfs::File& file) {
    if (allows(p, TU_ALLOW_EXEC))
        return true;
    return p.domain && p.domain->sources && p.domain->sources->files.find(uintptr_t(&file));
}

long library(Process& p, const char* name) {
    if (!p.domain->sources)
        return -TU_ENOENT;
    const auto length = string_bytes(name) - 1;
    const auto key = ipc::IpcNames::key(name, length);
    auto* entry = static_cast<Source*>(p.domain->sources->paths.find(key, name, length));
    return entry ? vfs::install_reference(*p.files, *entry->slot.file, true, library_rights)
                 : -TU_ENOENT;
}

long create(Process& parent, const tunix_worker& request, Domain*& domain) {
    domain = allocate<Domain>();
    if (!domain)
        return -TU_ENOMEM;
    if (request.hostname) {
        Arguments name(sizeof(domain->hostname) + sizeof(uintptr_t));
        if (auto error = name.append_user(*parent.space, uintptr_t(request.hostname)))
            return error == -TU_E2BIG ? -TU_ENAMETOOLONG : error;
        if (name.used == 1)
            return -TU_EINVAL;
        for (size_t i = 0; i + 1 < name.used; ++i)
            if (name.data[i] < '!' || name.data[i] > '~')
                return -TU_EINVAL;
        __builtin_memcpy(domain->hostname, name.data, name.used);
    } else if (parent.domain) {
        __builtin_memcpy(domain->hostname, parent.domain->hostname, sizeof(domain->hostname));
    }
    if (!request.library_count)
        return 0;
    domain->sources = allocate<Sources>();
    if (!domain->sources)
        return -TU_ENOMEM;
    for (size_t i = 0; i < request.library_count; ++i) {
        tunix_worker_library input{};
        if (!copy_from(*parent.space, &input, uintptr_t(request.libraries) + i * sizeof(input),
                       sizeof(input)))
            return -TU_EFAULT;
        if (auto error = domain->sources->add(parent, input))
            return error;
    }
    return 0;
}

void retain(Domain& domain) {
    __atomic_fetch_add(&domain.references, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&domain.members, 1u, __ATOMIC_RELAXED);
}

void leave(Domain& domain) {
    if (__atomic_sub_fetch(&domain.members, 1u, __ATOMIC_ACQ_REL))
        return;
    // Last exit, in thread context, after SEM_UNDO and VM retirement.
    // Unlink remaining objects before any observer releases the zombie.
    ipc::retire_semaphores(domain.names);
    ipc::retire_messages(domain.names);
    ipc::retire_sysv_memory(domain.names);
    ipc::retire_posix_queues(domain.names);
    ipc::retire_named_memory(domain.names);
    if (domain.sources)
        release(domain.sources);
    domain.sources = nullptr;
}

void put(Domain& domain) {
    if (!__atomic_sub_fetch(&domain.references, 1u, __ATOMIC_ACQ_REL))
        release(&domain);
}
}
