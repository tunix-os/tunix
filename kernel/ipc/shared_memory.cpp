#include <kernel/ipc.hpp>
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
    memory::deallocate(&shared);
}

void stat(vfs::File& file, tunix_stat& out) {
    auto& shared = *static_cast<SharedFile*>(file.context);
    out.st_mode = TU_S_IFREG | shared.mode;
    out.st_uid = shared.uid;
    out.st_gid = shared.gid;
    out.st_nlink = 1;
    out.st_ino = user::shared_identity(*shared.object);
    out.st_size = user::shared_size(*shared.object);
    out.st_blksize = 4096;
}

// Shared storage owns memory only, never file descriptions; passing it cannot
// create an SCM_RIGHTS cycle. Ordinary read/write and resizing are not exposed.
const vfs::Operations operations{nullptr, nullptr, nullptr, release, nullptr,
                                 nullptr, stat,    false,   true};
}

vfs::File* shared_file(user::SharedObject& object, uint32_t uid, uint32_t gid, unsigned flags,
                       bool resizable, unsigned mode) {
    auto* context = memory::allocate(sizeof(SharedFile), alignof(SharedFile));
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!context || !storage) {
        memory::deallocate(context);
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

long shared_resize(vfs::File& file, size_t bytes, vfs::FileSizeLimit& limit) {
    // The syscall pins this exact description and checks WRITE authority once.
    if (file.operations != &operations)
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
    if (file->operations == &operations) {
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

long shared_map(int descriptor, uintptr_t hint, size_t bytes, unsigned permissions, size_t offset) {
    auto& process = *user::current_task()->process;
    vfs::Descriptor description;
    const auto error = vfs::pin_description(*process.files, descriptor, 0, description);
    if (error)
        return error;
    long result = -TU_EINVAL;
    if (description.file->operations == &operations) {
        const bool writable = (__atomic_load_n(&description.file->flags, __ATOMIC_ACQUIRE) &
                               TU_O_ACCMODE) == TU_O_RDWR;
        const unsigned allowed =
            ((description.rights & TU_RIGHT_MAP_READ) ? unsigned(user::read) : 0u) |
            (writable && (description.rights & TU_RIGHT_MAP_WRITE) &&
                     (description.rights & TU_RIGHT_MAP_READ)
                 ? unsigned(user::write)
                 : 0u);
        result = user::map_shared(*process.space, hint, bytes, permissions,
                                  *static_cast<SharedFile*>(description.file->context)->object,
                                  offset, allowed, nullptr,
                                  static_cast<SharedFile*>(description.file->context)->resizable);
    }
    vfs::put(description.file);
    return result;
}
}
