#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
struct Name {
    unsigned references = 1;
    char text[64]{};
    bool semaphore;
    uint32_t uid, gid, mode;
    user::SharedObject* object;
};

// Names retain storage; open files/mappings retain the backing independently.
// Shared-object quotas bound both named and unlinked storage, including empty objects.
thread::Mutex namespace_lock;
Name* names[64];

struct Guard {
    Guard() {
        if (!namespace_lock.lock())
            debug::panic("named-ipc", "no thread context");
    }

    ~Guard() {
        namespace_lock.unlock();
    }
};

void put(Name& name) {
    if (__atomic_sub_fetch(&name.references, 1u, __ATOMIC_ACQ_REL))
        return;
    user::release_shared(*name.object);
    memory::deallocate(&name);
}

bool equal(const char* a, const char* b) {
    for (unsigned i = 0; i < 64; ++i) {
        if (a[i] != b[i])
            return false;
        if (!a[i])
            return true;
    }
    return false;
}

long read_name(uintptr_t address, char (&name)[64]) {
    for (unsigned i = 0; i < 64; ++i) {
        if (address > UINTPTR_MAX - i ||
            !user::copy_from(*user::current_task()->process->space, name + i, address + i, 1))
            return -TU_EFAULT;
        if (!name[i])
            return i > 1 ? 0 : -TU_EINVAL;
        if ((!i && name[i] != '/') || (i && name[i] == '/'))
            return -TU_EINVAL;
    }
    return -TU_ENAMETOOLONG;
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
    char text[64]{};
    auto error = read_name(address, text);
    if (error)
        return error;
    const auto credentials = user::credentials(process);
    unsigned mask;
    {
        LockedIrq guard(process.authority_lock);
        mask = process.creation_mask;
    }
    // A sleeping namespace transaction serializes create/unlink/truncate.
    // It never spans a service call or wait on another process. File-slot
    // reservation happens before publishing a new name, with rollback on failure.
    Guard guard;
    Name* name = nullptr;
    unsigned empty = 64;
    for (unsigned i = 0; i < 64; ++i) {
        if (!names[i])
            empty = i;
        else if (names[i]->semaphore == semaphore && equal(names[i]->text, text))
            name = names[i];
    }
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
        if (empty == 64)
            return -TU_ENOSPC;
        if (semaphore && value > INT32_MAX)
            return -TU_EINVAL;
        auto* storage = memory::allocate(sizeof(Name), alignof(Name));
        if (!storage)
            return -TU_ENOMEM;
        name = new (storage) Name{};
        name->object = user::create_shared(semaphore ? 4096 : 0, credentials.user.real, error);
        if (!name->object) {
            memory::deallocate(name);
            return error;
        }
        if (semaphore) {
            // Native semaphore storage v1: token/waiter atomic, dead, shared.
            const struct {
                uint64_t state;
                uint32_t dead, shared;
            } initial{value, 0, 1};

            if (!user::initialize_shared(*name->object, &initial, sizeof(initial))) {
                put(*name);
                return -TU_ENOMEM;
            }
        }
        for (unsigned i = 0; i < 64; ++i)
            name->text[i] = text[i];
        name->semaphore = semaphore;
        name->uid = credentials.user.effective;
        name->gid = credentials.group.effective;
        name->mode = mode & ~mask & 0777;
        created = true;
    }
    auto* file = shared_file(*name->object, name->uid, name->gid, flags & TU_O_ACCMODE, !semaphore,
                             name->mode);
    if (!file) {
        if (created)
            put(*name);
        return -TU_ENOMEM;
    }

    struct Context {
        Name* name;
        unsigned slot;
        bool created, truncate;
        long result;
        bool called = false;
    } context{name, empty, created, bool(flags & TU_O_TRUNC), -TU_EMFILE};

    vfs::Descriptor description{file, TU_RIGHT_ALL, true};
    const auto installed = vfs::install_received(
        *process.files, &description, 1, true,
        [](void* pointer, const int* slots, unsigned count) {
            auto& context = *static_cast<Context*>(pointer);
            context.called = true;
            if (!count)
                return false;
            if (context.truncate) {
                context.result = user::resize_shared(*context.name->object, 0);
                if (context.result)
                    return false;
            }
            if (context.created)
                names[context.slot] = context.name;
            context.result = slots[0];
            return true;
        },
        &context);
    vfs::put(file);
    if (created && (installed < 0 || context.result < 0))
        put(*name);
    return installed < 0 && !context.called ? installed : context.result;
}

long named_memory_unlink(uintptr_t address, bool semaphore) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    char text[64]{};
    auto error = read_name(address, text);
    if (error)
        return error;
    const auto credentials = user::credentials(process);
    Name* removed = nullptr;
    {
        Guard guard;
        for (auto& name : names)
            if (name && name->semaphore == semaphore && equal(name->text, text)) {
                if (credentials.user.effective && credentials.user.effective != name->uid)
                    return -TU_EACCES;
                removed = name;
                name = nullptr;
                break;
            }
    }
    if (!removed)
        return -TU_ENOENT;
    put(*removed);
    return 0;
}
}
