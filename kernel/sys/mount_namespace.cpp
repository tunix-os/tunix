// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compatibility.hpp>
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include "../proc/exec_arguments.hpp"
#include <kernel/heap.hpp>
#include <tunix/mount_namespace.h>
#include <new>

namespace kernel::user {
namespace {
struct Handle {
    FsContext* context;
    unsigned rights;
    task_resource::Ticket charge;
};

void close_handle(vfs::File& file) {
    auto* handle = static_cast<Handle*>(file.context);
    release_fs_context(handle->context);
    handle->~Handle();
    memory::deallocate(handle);
}

void handle_stat(vfs::File& file, tunix_stat& out) {
    auto& handle = *static_cast<Handle*>(file.context);
    out.st_mode = TU_S_IFREG | 0400;
    out.st_nlink = 1;
    out.st_ino = vfs::namespace_identity(*handle.context->mounts);
}

// Namespace backing owns no descriptor references. Passing a handle cannot
// create an SCM_RIGHTS reference cycle. Rights live in this immutable object;
// transfer never amplifies them, even if the receiver resets its FD rights.
const vfs::Operations operations{nullptr,     nullptr, nullptr, close_handle, nullptr, nullptr,
                                 handle_stat, false,   true,    nullptr,      true};

FsContext* snapshot(FsContext& source) {
    auto* result = create_fs_context();
    if (!result)
        return nullptr;
    LockedIrq guard(source.lock);
    result->mounts = source.mounts;
    vfs::retain(*result->mounts);
    result->root = source.root;
    result->cwd = source.cwd;
    result->creation_mask = source.creation_mask;
    return result;
}

long publish(FsContext& context, unsigned rights, uint64_t descriptor_rights) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(Handle) + sizeof(vfs::File)) != task_resource::Error::none)
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(Handle), alignof(Handle));
    auto* file_storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage || !file_storage) {
        memory::deallocate(storage);
        memory::deallocate(file_storage);
        return -TU_ENOMEM;
    }
    retain_fs_context(context);
    auto* handle =
        new (storage) Handle{&context, rights, static_cast<task_resource::Ticket&&>(charge)};
    auto* file = new (file_storage) vfs::File{};
    file->context = handle;
    file->operations = &operations;
    auto& files = *current_task()->process->files;
    vfs::Reservation reservation;
    long result = vfs::reserve_descriptors(files, 1, reservation);
    if (!result) {
        result = reservation.slots()[0];
        const vfs::Descriptor description{file, descriptor_rights, true};
        if (!vfs::commit_descriptors(files, reservation, &description)) {
            vfs::cancel_descriptors(files, reservation);
            result = -TU_EIO;
        }
    }
    vfs::put(file);
    return result;
}

struct Pin {
    vfs::File* file = nullptr;
    FsContext* context = nullptr;
    unsigned rights = 0;
    uint64_t descriptor_rights = TU_RIGHT_ALL;

    ~Pin() {
        release_fs_context(context);
        vfs::put(file);
    }
};
}

static long project(FsContext& destination, Process& parent, Process& child,
                    const tunix_worker_directory* input) {
    tunix_worker_directory entry{};
    if (!copy_from(*parent.space, &entry, uintptr_t(input), sizeof(entry)))
        return -TU_EFAULT;
    const bool writable = entry.flags & TU_WORKER_WRITABLE;
    if (entry.flags && entry.flags != TU_WORKER_COMPAT_VIEW && entry.flags != TU_WORKER_WRITABLE)
        return -TU_EINVAL;
    if (writable && !confinement::allows(child, TU_ALLOW_MUTATE_PATHS))
        return -TU_EPERM;
    const auto needed = TU_RIGHT_ALL & ~(writable ? uint64_t(0) : confinement::path_mutations);
    Pin pin;
    if (auto error = vfs::get(*parent.files, entry.source, needed, pin.file))
        return error;
    const auto& path = pin.file->entry;
    if (!path || !vfs::directory(*path))
        return -TU_ENOTDIR;
    if (entry.flags == TU_WORKER_COMPAT_VIEW && !compatibility::published_root(path))
        return -TU_EPERM;
    if (!path.view() || path->node->mount->filesystem->deferred)
        return -TU_ENOTSUP;
    if (!vfs::permitted(*path->node, child.credentials, 1))
        return -TU_EACCES;
    Arguments name(TU_PATH_MAX + sizeof(uintptr_t));
    if (auto error = name.append_user(*parent.space, uintptr_t(entry.target)))
        return error;
    if (name.data[0] != '/')
        return -TU_EINVAL;
    vfs::Path target;
    if (auto error = vfs::resolve(destination.root, name.data, target, &child.credentials, false,
                                  false, destination.mounts))
        return error;
    return vfs::project_directory(*parent.filesystem->mounts, path, *destination.mounts, target,
                                  writable);
}

// Resolve an initial working directory only in the completed worker
// namespace. This cannot grant authority to walk from the caller's cwd.
static long initial_directory(FsContext& context, Process& parent, Process& child,
                              const char* path) {
    Arguments name(TU_PATH_MAX + sizeof(uintptr_t));
    if (auto error = name.append_user(*parent.space, uintptr_t(path)))
        return error;
    if (name.data[0] != '/')
        return -TU_EINVAL;
    vfs::Path target;
    if (auto error = vfs::resolve(context.root, name.data, target, &child.credentials, false, true,
                                  context.mounts))
        return error;
    if (!vfs::directory(*target))
        return -TU_ENOTDIR;
    if (!vfs::permitted(*target->node, child.credentials, 1))
        return -TU_EACCES;
    context.cwd.swap(target);
    return 0;
}

long confinement::private_filesystem(Process& child, Process& parent,
                                     const tunix_worker_view& extended) {
    const auto& request = extended.base;
    const bool restricted = request.flags & (TU_WORKER_LINUX_X86_64 | TU_WORKER_PRIVATE_VIEW);
    const auto fd = request.mounts;
    const auto subtree = bool(request.flags & TU_WORKER_ROOT_FD);
    Pin pin;
    auto* source = child.filesystem; // prepare_process already took a coherent snapshot
    if (fd != TU_NS_CURRENT && (parent.capability_mode || !allows(parent, TU_ALLOW_PATHS)))
        return -TU_EPERM;
    if (subtree) {
        // An ambient root cannot encode narrower per-operation rights.
        // Retain the exact directory and let the snapshot validate its view.
        const uint64_t required =
            TU_RIGHT_ALL &
            ~((!restricted && (request.allowed & TU_ALLOW_MUTATE_PATHS)) ? uint64_t(0)
                                                                         : path_mutations);
        if (auto error = vfs::get(*parent.files, fd, required, pin.file))
            return error;
        const auto& path = pin.file->entry;
        if (!path || !vfs::directory(*path))
            return -TU_ENOTDIR;
        if (!path.view() || path->node->mount->filesystem->deferred)
            return -TU_ENOTSUP;
        if (!vfs::permitted(*path->node, child.credentials, 1))
            return -TU_EACCES;
    } else if (fd != TU_NS_CURRENT) {
        // A nested launcher may narrow its root again, never replace
        // that boundary with a wider namespace received over IPC.
        if (source->root.view() && source->root.view()->directory_root)
            return -TU_EPERM;
        if (auto error = vfs::get(*parent.files, fd, TU_RIGHT_IOCTL, pin.file))
            return error;
        if (pin.file->operations != &operations)
            return -TU_EINVAL;
        const auto& handle = *static_cast<Handle*>(pin.file->context);
        if ((TU_NS_COPY | TU_NS_JOIN) & ~handle.rights)
            return -TU_EPERM;
        source = handle.context;
    }
    auto* result = create_fs_context();
    if (!result)
        return -TU_ENOMEM;
    const auto& root = subtree ? pin.file->entry : source->root;
    const auto error = vfs::clone_mount_namespace(
        *source->mounts, root, subtree ? root : source->cwd, result->mounts, result->root,
        result->cwd, child.credentials.user.effective,
        !subtree     ? vfs::MountClone::detached
        : restricted ? vfs::MountClone::readonly_tree
                     : vfs::MountClone::subtree);
    if (!error) {
        if (request.flags & TU_WORKER_DEVICES) {
            vfs::Path target;
            long failure = vfs::resolve(result->root, "/dev", target, &child.credentials, false,
                                        false, result->mounts);
            if (!failure)
                failure = vfs::project_worker_devices(*result->mounts, target);
            if (!failure && (request.flags & TU_WORKER_LINUX_X86_64))
                failure = mount_self(*result, child.credentials);
            if (!failure && (request.flags & TU_WORKER_SCRATCH)) {
                auto scratch = [&](const char* path) -> long {
                    vfs::Path cover;
                    if (auto error =
                            vfs::namespace_resolve(*result->mounts, result->root, path, cover,
                                                   &child.credentials, false, false))
                        return error;
                    return vfs::project_scratch(*result->mounts, cover, child.credentials);
                };
                failure = scratch("/tmp");
                if (!failure && (request.allowed & TU_ALLOW_NAMED_IPC))
                    failure = scratch("/dev/shm");
            }
            if (failure) {
                release_fs_context(result);
                return failure;
            }
        }
        for (size_t i = 0; i < extended.directory_count; ++i) {
            if (auto failure = project(*result, parent, child, extended.directories + i)) {
                release_fs_context(result);
                return failure;
            }
        }
    }
    if (error) {
        release_fs_context(result);
        return error;
    }
    if (extended.working_directory) {
        if (auto failure = initial_directory(*result, parent, child, extended.working_directory)) {
            release_fs_context(result);
            return failure;
        }
    }
    result->creation_mask = child.filesystem->creation_mask;
    release_fs_context(child.filesystem);
    child.filesystem = result;
    return 0;
}

long namespace_control(uint64_t operation, int fd, unsigned flags, uintptr_t output) {
    if (operation > TU_NS_COMPAT || (operation != TU_NS_QUERY && output) ||
        (operation == TU_NS_OPEN && (fd != TU_NS_CURRENT || (flags & ~TU_NS_RIGHTS))) ||
        (operation == TU_NS_CLONE && (flags & ~TU_NS_ISOLATE)) ||
        (operation == TU_NS_COMPAT && flags) ||
        ((operation == TU_NS_ENTER || operation == TU_NS_QUERY) && flags) ||
        (operation == TU_NS_NARROW && (flags & ~TU_NS_RIGHTS)))
        return -TU_EINVAL;
    auto& process = *current_task()->process;
    // Namespace creation/entry must never restore pathname authority after
    // capability-mode confinement. Previously delegated handles remain queryable.
    if (capability_mode(process) && operation != TU_NS_QUERY && operation != TU_NS_NARROW)
        return -TU_EPERM;
    if (operation == TU_NS_COMPAT) {
        auto* source = snapshot(*process.filesystem);
        auto* prepared = create_fs_context();
        if (!source || !prepared) {
            release_fs_context(source);
            release_fs_context(prepared);
            return -TU_ENOMEM;
        }
        long result = vfs::clone_mount_namespace(*source->mounts, source->root, source->cwd,
                                                 prepared->mounts, prepared->root, prepared->cwd,
                                                 credentials(process).user.effective);
        if (!result)
            result = vfs::namespace_isolate(*prepared->mounts);
        uint64_t transaction = 0;
        if (!result)
            result = compatibility::populate(fd, *prepared, transaction);
        if (!result)
            result = publish(*prepared, TU_NS_RIGHTS, TU_RIGHT_ALL);
        if (result < 0)
            compatibility::cancel(transaction);
        release_fs_context(prepared);
        release_fs_context(source);
        return result;
    }
    Pin pin;
    if (fd == TU_NS_CURRENT) {
        if (operation == TU_NS_ENTER || operation == TU_NS_NARROW)
            return -TU_EBADF;
        pin.context = snapshot(*process.filesystem);
        pin.rights = TU_NS_RIGHTS;
    } else {
        vfs::Descriptor description;
        if (auto error = vfs::pin_description(*process.files, fd, TU_RIGHT_IOCTL, description))
            return error;
        pin.file = description.file;
        pin.descriptor_rights = description.rights;
        if (pin.file->operations != &operations)
            return -TU_EINVAL;
        auto& handle = *static_cast<Handle*>(pin.file->context);
        pin.context = handle.context;
        retain_fs_context(*pin.context);
        pin.rights = handle.rights;
    }
    if (!pin.context)
        return -TU_ENOMEM;
    const unsigned required = operation == TU_NS_QUERY   ? TU_NS_INSPECT
                              : operation == TU_NS_CLONE ? TU_NS_COPY
                              : operation == TU_NS_ENTER ? TU_NS_JOIN
                                                         : 0;
    if (required & ~pin.rights)
        return -TU_EPERM;
    if (operation == TU_NS_QUERY) {
        const tunix_namespace_info info{
            1, sizeof(info), vfs::namespace_identity(*pin.context->mounts), pin.rights, 0};
        return copy_to(*process.space, output, &info, sizeof(info)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_NS_OPEN || operation == TU_NS_NARROW) {
        if (flags & ~pin.rights)
            return -TU_EPERM;
        return publish(*pin.context, flags, pin.descriptor_rights);
    }
    auto* prepared = create_fs_context();
    if (!prepared)
        return -TU_ENOMEM;
    long result;
    if (operation == TU_NS_CLONE) {
        result = vfs::clone_mount_namespace(*pin.context->mounts, pin.context->root,
                                            pin.context->cwd, prepared->mounts, prepared->root,
                                            prepared->cwd, credentials(process).user.effective);
        if (!result && (flags & TU_NS_ISOLATE))
            result = vfs::namespace_isolate(*prepared->mounts);
        if (!result)
            result = publish(*prepared, pin.rights, pin.descriptor_rights);
    } else {
        prepared->mounts = pin.context->mounts;
        vfs::retain(*prepared->mounts);
        prepared->root = pin.context->root;
        prepared->cwd = pin.context->cwd;
        result = enter_fs_context(*prepared);
    }
    release_fs_context(prepared);
    return result;
}
}
