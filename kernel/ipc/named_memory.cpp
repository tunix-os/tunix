// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc_namespace.hpp>
#include <kernel/ram_copy.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
constexpr size_t semaphore_prefix_bytes = sizeof("sem.") - 1;

struct Name {
    IpcName entry;
    uint32_t uid, gid, mode;
    user::SharedObject* object;

    char* text() {
        return reinterpret_cast<char*>(this + 1);
    }
};

// Names retain storage; open files/mappings retain the backing independently.
// Shared-object quotas bound both named and unlinked storage, including empty objects.
struct Guard {
    thread::Mutex& namespace_lock = current_namespace().shared_lock;

    Guard() {
        if (!namespace_lock.lock())
            debug::panic("named-ipc", "no thread context");
    }

    ~Guard() {
        namespace_lock.unlock();
    }
};

void destroy(Name& name) {
    user::release_shared(*name.object);
    ipc::funded::deallocate(&name);
}
}

long named_memory_open(uintptr_t address, unsigned flags, unsigned mode, bool semaphore,
                       unsigned value) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    const unsigned allowed = TU_O_CREAT | TU_O_EXCL | TU_O_CLOEXEC | TU_O_ACCMODE |
                             (semaphore ? 0u : unsigned(TU_O_TRUNC));
    if ((flags & ~allowed) ||
        ((flags & TU_O_ACCMODE) != TU_O_RDONLY && (flags & TU_O_ACCMODE) != TU_O_RDWR))
        return -TU_EINVAL;
    if (semaphore)
        flags = (flags & ~TU_O_ACCMODE) | TU_O_RDWR;
    if ((flags & TU_O_TRUNC) && (flags & TU_O_ACCMODE) != TU_O_RDWR)
        return -TU_EACCES;
    char text[ipc_name_bytes];
    const auto length =
        read_ipc_name(*process.space, address, text, semaphore ? semaphore_prefix_bytes : 0);
    if (length < 0)
        return length;
    auto& names = current_namespace().shared;
    const auto key = IpcNames::key(text, length, semaphore);
    const auto credentials = user::credentials(process);
    const auto mask = user::creation_mask(process);
    // A sleeping namespace transaction serializes create/unlink/truncate.
    // It never spans a service call or wait on another process. File-slot
    // reservation happens before publishing a new name, with rollback on failure.
    Guard guard;
    auto* name = static_cast<Name*>(names.find(key, text, length));
    bool created = false;
    if (name) {
        if ((flags & (TU_O_CREAT | TU_O_EXCL)) == (TU_O_CREAT | TU_O_EXCL))
            return -TU_EEXIST;
        if (!credentials.allows(name->mode, name->uid, name->gid,
                                (flags & TU_O_ACCMODE) == TU_O_RDWR ? 6 : 4))
            return -TU_EACCES;
    } else {
        if (!(flags & TU_O_CREAT))
            return -TU_ENOENT;
        if (semaphore && value > INT32_MAX)
            return -TU_EINVAL;
        auto* storage = ipc::funded::allocate(sizeof(Name) + length + 1, alignof(Name));
        if (!storage)
            return -TU_ENOMEM;
        name = new (storage) Name{};
        long error;
        name->object = user::create_shared(semaphore ? memory::page_size : 0, credentials.user.real,
                                           error, true);
        if (!name->object) {
            ipc::funded::deallocate(name);
            return error;
        }
        if (semaphore) {
            // Native semaphore storage v1: token/waiter atomic, dead, shared.
            const struct {
                uint64_t state;
                uint32_t dead, shared;
            } initial{value, 0, 1};

            if (!user::initialize_shared(*name->object, &initial, sizeof(initial))) {
                destroy(*name);
                return -TU_ENOMEM;
            }
        }
        name->entry = {{}, nullptr, name->text(), size_t(length), name};
        x86::copy_ram(name->text(), text, length + 1);
        name->uid = credentials.user.effective;
        name->gid = credentials.group.effective;
        name->mode = mode & ~mask & 0777;
        created = true;
    }
    auto* file = shared_file(*name->object, name->uid, name->gid, flags & TU_O_ACCMODE, !semaphore,
                             name->mode);
    if (!file) {
        if (created)
            destroy(*name);
        return -TU_ENOMEM;
    }

    struct Context {
        Name* name;
        bool truncate;
        long result = 0;
    } context{name, bool(flags & TU_O_TRUNC)};

    vfs::Descriptor description{file, TU_RIGHT_ALL, true};
    const auto installed = vfs::install_received(
        *process.files, &description, 1, true,
        [](void* pointer, const int* slots, unsigned count) {
            auto& context = *static_cast<Context*>(pointer);
            if (!count) {
                context.result = -TU_EMFILE;
                return false;
            }
            if (context.truncate) {
                context.result = user::resize_shared(*context.name->object, 0);
                if (context.result)
                    return false;
            }
            context.result = slots[0];
            return true;
        },
        &context);
    vfs::put(file);
    if (installed < 0) {
        if (created)
            destroy(*name);
        return context.result < 0 ? context.result : installed;
    }
    if (created)
        names.insert(name->entry, key);
    return context.result;
}

long named_memory_unlink(uintptr_t address, bool semaphore) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    char text[ipc_name_bytes];
    const auto length =
        read_ipc_name(*process.space, address, text, semaphore ? semaphore_prefix_bytes : 0);
    if (length < 0)
        return length;
    auto& names = current_namespace().shared;
    const auto key = IpcNames::key(text, length, semaphore);
    const auto credentials = user::credentials(process);
    Name* removed = nullptr;
    {
        Guard guard;
        removed = static_cast<Name*>(names.find(key, text, length));
        if (!removed)
            return -TU_ENOENT;
        if (credentials.user.effective && credentials.user.effective != removed->uid)
            return -TU_EACCES;
        names.remove(removed->entry, key);
    }
    destroy(*removed);
    return 0;
}

// Last live process has retired. Existing descriptor or mapping owners
// retain their own shared-object pins, just like an explicit unlink.
void retire_named_memory(Namespace& names) {
    while (auto* owner = names.shared.take_first())
        destroy(*static_cast<Name*>(owner));
}
}
