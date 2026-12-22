// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/ipc.hpp>
#include <tunix/memfd.h>
#include <tunix/nic_queue.h>
#include <kernel/heap.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
struct SharedFile {
    user::SharedObject* object;
    uint32_t uid, gid, mode;
    bool resizable;
};

void release(vfs::File& file) {
    auto& shared = *static_cast<SharedFile*>(file.context);
    user::release_shared(*shared.object);
    ipc::funded::deallocate(&shared);
}

void stat(vfs::File& file, tunix_stat& out) {
    auto& shared = *static_cast<SharedFile*>(file.context);
    out.st_mode = TU_S_IFREG | shared.mode;
    out.st_uid = shared.uid;
    out.st_gid = shared.gid;
    out.st_nlink = file.operations->seekable ? 0 : 1;
    out.st_ino = user::shared_identity(*shared.object);
    out.st_size = user::shared_size(*shared.object);
    out.st_blksize = 4096;
}

// A memory object cannot retain another file. Its descriptors may therefore
// travel through SCM_RIGHTS without creating file-ownership cycles.
constexpr vfs::Operations operations{nullptr, nullptr, nullptr, release, nullptr,
                                     nullptr, stat,    false,   true};

long sequential(vfs::File& file, vfs::Transfer& transfer, size_t bytes, bool writing) {
    int64_t cursor;
    if (!vfs::position_begin(file, cursor))
        return -TU_EINTR;
    uint64_t offset = cursor;
    const bool append = writing && (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_APPEND);
    auto& object = *static_cast<SharedFile*>(file.context)->object;
    const auto result = user::shared_io(object, transfer, bytes, offset, writing, append);
    vfs::position_end(file, result > 0 ? int64_t(offset) : cursor);
    return result;
}

constexpr auto memory_operations = [] {
    auto ops = operations;
    ops.seekable = true;
    ops.read = [](vfs::File& file, vfs::Transfer& t, size_t n) {
        return sequential(file, t, n, false);
    };
    ops.write = [](vfs::File& file, vfs::Transfer& t, size_t n) {
        return sequential(file, t, n, true);
    };
    ops.read_at = [](vfs::File& file, vfs::Transfer& t, size_t n, uint64_t offset) {
        return user::shared_io(*static_cast<SharedFile*>(file.context)->object, t, n, offset, false,
                               false);
    };
    ops.write_at = [](vfs::File& file, vfs::Transfer& t, size_t n, uint64_t offset) {
        return user::shared_io(*static_cast<SharedFile*>(file.context)->object, t, n, offset, true,
                               false);
    };
    ops.sync = [](vfs::File&, vfs::SyncIntent) { return 0L; };
    return ops;
}();

bool shared_description(const vfs::File& file) {
    return file.operations == &operations || file.operations == &memory_operations;
}
}

vfs::File* shared_file(user::SharedObject& object, uint32_t uid, uint32_t gid, unsigned flags,
                       bool resizable, unsigned mode) {
    auto* context = ipc::funded::allocate(sizeof(SharedFile), alignof(SharedFile));
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!context || !storage) {
        ipc::funded::deallocate(context);
        memory::deallocate(storage);
        return nullptr;
    }
    user::retain_shared(object);
    auto& file = *new (storage) vfs::File{};
    file.operations = &operations;
    file.context = new (context) SharedFile{&object, uid, gid, mode, resizable};
    file.flags = flags;
    return &file;
}

long shared_create(size_t bytes, unsigned flags) {
    if ((flags & ~TU_O_CLOEXEC) || !bytes || (bytes & 4095))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    const auto credentials = user::credentials(process);
    long error;
    auto* object = user::create_shared(bytes, credentials.user.real, error);
    if (!object)
        return error;
    auto* file = shared_file(*object, credentials.user.effective, credentials.group.effective,
                             TU_O_RDWR, false);
    user::release_shared(*object);
    if (!file)
        return -TU_ENOMEM;
    const auto result = vfs::install_reference(*process.files, *file, flags & TU_O_CLOEXEC);
    vfs::put(file);
    return result;
}

long memfd_create(uintptr_t name, uint64_t flags) {
    if (flags & ~uint64_t(TU_MFD_CLOEXEC | TU_MFD_ALLOW_SEALING | TU_MFD_NOEXEC_SEAL))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    // The label may be empty or contain slashes. Check it through its
    // terminator only, independently of all pathname and IPC namespaces.
    char label[TU_MEMFD_NAME_MAX + 1];
    size_t done = 0;
    while (done < sizeof(label)) {
        const auto left = 4096 - ((name + done) & 4095);
        const auto count = left < sizeof(label) - done ? left : sizeof(label) - done;
        if (!user::copy_from(*process.space, label + done, name + done, count))
            return -TU_EFAULT;
        const auto end = done + count;
        while (done < end && label[done])
            ++done;
        if (done < end)
            break;
    }
    if (done == sizeof(label))
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    long result;
    auto* object = user::create_shared(0, credentials.user.real, result, true, true);
    if (!object)
        return result;
    const unsigned seals = ((flags & TU_MFD_ALLOW_SEALING) ? 0u : unsigned(TU_SHM_SEAL_SEAL)) |
                           ((flags & TU_MFD_NOEXEC_SEAL) ? TU_SHM_SEAL_EXEC : 0u);
    if (seals)
        user::seal_shared(*object, seals);
    auto* file = shared_file(*object, credentials.user.effective, credentials.group.effective,
                             TU_O_RDWR, true);
    user::release_shared(*object);
    if (!file)
        return -TU_ENOMEM;
    file->operations = &memory_operations;
    result = vfs::install_reference(*process.files, *file, flags & TU_MFD_CLOEXEC);
    vfs::put(file);
    return result;
}

long memfd_control(int descriptor, uint64_t seals, bool add) {
    constexpr unsigned common = TU_F_SEAL_GROW | TU_F_SEAL_FUTURE_WRITE | TU_F_SEAL_EXEC;
    if (add && (seals & ~uint64_t(common | TU_F_SEAL_WRITE | TU_F_SEAL_SHRINK | TU_F_SEAL_SEAL)))
        return -TU_EINVAL;
    unsigned native = seals & common;
    if (seals & TU_F_SEAL_SEAL)
        native |= TU_SHM_SEAL_SEAL;
    if (seals & TU_F_SEAL_WRITE)
        native |= TU_SHM_SEAL_WRITE;
    if (seals & TU_F_SEAL_SHRINK)
        native |= TU_SHM_SEAL_SHRINK;
    const auto result = shared_control(descriptor, native, add);
    if (result < 0 || add)
        return result;
    unsigned mask = result & common;
    if (result & TU_SHM_SEAL_SEAL)
        mask |= TU_F_SEAL_SEAL;
    if (result & TU_SHM_SEAL_WRITE)
        mask |= TU_F_SEAL_WRITE;
    if (result & TU_SHM_SEAL_SHRINK)
        mask |= TU_F_SEAL_SHRINK;
    return mask;
}

long shared_resize(vfs::File& file, size_t bytes, vfs::FileSizeLimit& limit) {
    // The syscall pins this exact description and checks WRITE authority once.
    if (!shared_description(file))
        return -TU_EINVAL;
    auto& shared = *static_cast<SharedFile*>(file.context);
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) != TU_O_RDWR)
        return -TU_EBADF;
    return shared.resizable ? user::resize_shared(*shared.object, bytes, &limit) : -TU_EINVAL;
}

long shared_control(int descriptor, unsigned seals, bool add) {
    vfs::File* file;
    const auto error = vfs::get(*user::current_task()->process->files, descriptor,
                                add ? TU_RIGHT_SEAL : TU_RIGHT_STAT, file);
    if (error)
        return error;
    long result = -TU_EINVAL;
    if (shared_description(*file)) {
        auto& object = *static_cast<SharedFile*>(file->context)->object;
        if (add && (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) != TU_O_RDWR)
            result = -TU_EBADF;
        else
            result = add ? user::seal_shared(object, seals) : long(user::shared_seals(object));
    }
    vfs::put(file);
    return result;
}

long nic_buffer_map(int descriptor, bool write, uint64_t& address, uint64_t& identity,
                    uint32_t& bytes) {
    auto& process = *user::current_task()->process;
    vfs::Descriptor description;
    auto error =
        vfs::pin_description(*process.files, descriptor,
                             TU_RIGHT_MAP_READ | (write ? TU_RIGHT_MAP_WRITE : 0), description);
    if (error)
        return error;
    auto& file = *description.file;
    error = -TU_EINVAL;
    if (file.operations == &operations) {
        auto& shared = *static_cast<SharedFile*>(file.context);
        if (!shared.resizable && user::shared_size(*shared.object) &&
            user::shared_size(*shared.object) <= TU_NIC_BUFFER_MAX_BYTES &&
            (!write ||
             (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_RDWR)) {
            const unsigned permissions = user::read | (write ? unsigned(user::write) : 0u);
            bytes = user::shared_size(*shared.object);
            const auto mapped = user::map_shared(*process.space, 0, bytes, permissions,
                                                 *shared.object, 0, permissions);
            error = mapped < 0 ? mapped : 0;
            if (!error) {
                address = mapped;
                identity = user::shared_identity(*shared.object);
            }
        }
    }
    vfs::put(description.file);
    return error;
}

long map_sealed_shared(int descriptor, user::Space& target, size_t bytes, uint64_t& identity) {
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error = vfs::get(*process.files, descriptor, TU_RIGHT_MAP_READ, file);
    if (error)
        return error;
    long result = -TU_EINVAL;
    if (file->operations == &operations) {
        auto& shared = *static_cast<SharedFile*>(file->context);
        if (!shared.resizable && bytes <= user::shared_size(*shared.object) &&
            (user::shared_seals(*shared.object) & TU_SHM_SEAL_WRITE)) {
            identity = user::shared_identity(*shared.object);
            result = user::map_shared(target, 0, bytes, user::read, *shared.object, 0, user::read);
            // Populate before publication so memory pressure is reported to
            // the caller instead of faulting the provider while it validates.
            if (result >= 0)
                for (size_t offset = 0; offset < bytes; offset += 4096) {
                    unsigned char value;
                    if (!user::copy_from(target, &value, uintptr_t(result) + offset, 1)) {
                        user::unmap_shared_if(target, result, bytes, identity);
                        result = -TU_ENOMEM;
                        break;
                    }
                }
        }
    }
    vfs::put(file);
    return result;
}

long shared_map(const vfs::Descriptor& description, uintptr_t hint, size_t bytes,
                unsigned permissions, size_t offset, unsigned placement, bool private_copy) {
    auto& process = *user::current_task()->process;
    if (private_copy && description.file->operations != &memory_operations)
        return -TU_ENOTSUP;
    long result = -TU_EINVAL;
    if (shared_description(*description.file)) {
        const bool writable = (__atomic_load_n(&description.file->flags, __ATOMIC_ACQUIRE) &
                               TU_O_ACCMODE) == TU_O_RDWR;
        const unsigned allowed =
            ((description.rights & TU_RIGHT_MAP_READ) ? unsigned(user::read) : 0u) |
            ((private_copy || (writable && (description.rights & TU_RIGHT_MAP_WRITE))) &&
                     (description.rights & TU_RIGHT_MAP_READ)
                 ? unsigned(user::write)
                 : 0u);
        result = user::map_shared(*process.space, hint, bytes, permissions,
                                  *static_cast<SharedFile*>(description.file->context)->object,
                                  offset, allowed, nullptr,
                                  static_cast<SharedFile*>(description.file->context)->resizable,
                                  placement, private_copy);
    }
    return result;
}
}
