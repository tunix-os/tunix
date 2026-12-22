// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../proc/user_internal.hpp"
#include "media.hpp"
#include <kernel/device_tree.hpp>
#include <tunix/internal/device_names.hpp>
#include <kernel/partition_media.hpp>
#include <kernel/storage_control.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/boot_root.hpp>
#include <kernel/volume_selector.hpp>
#include <kernel/ext2_vfs.hpp>
#include <kernel/fat32_vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>
#include <tunix/mount.h>
#include <tunix/storage.h>
#include <new>

namespace kernel::user {
namespace {
using storage::resolve_volume;
using storage::Volume;
using storage::volume_name;

// This gate serializes administrative preparation/instance ownership only.
// Normal VFS IO, mount snapshots and namespace traversal never acquire it.
thread::Mutex administration;

struct Guard {
    bool held;

    Guard() : held(administration.lock()) {}

    ~Guard() {
        if (held)
            administration.unlock();
    }
};

template <class T> T* make() {
    void* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

template <class T> void destroy(T* p) {
    if (p) {
        p->~T();
        memory::deallocate(p);
    }
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

template <size_t N> bool terminated(const char (&text)[N]) {
    for (char c : text)
        if (!c)
            return true;
    return false;
}

void text(char* out, const char* in, unsigned capacity) {
    unsigned n = 0;
    while (in[n] && n + 1 < capacity) {
        out[n] = in[n];
        ++n;
    }
    out[n] = 0;
}

// Objects retain backing lifetime independently of attachments. Namespace clones
// share these instances, not duplicate inode caches or conflicting write epochs.
struct Instance {
    Instance* next = nullptr; ///< Administrative list. Only published instances own a link.
    Volume volume;
    bool fat = false;
    // Only a view created by the media path may later be detached by it.
    uint64_t media_attachment = 0;
    ext2::Filesystem ext2;
    fat32::Filesystem fat32;

    vfs::Path root() const {
        return fat ? fat32.root() : ext2.root();
    }
};

Instance* instances;

void collect() {
    auto** link = &instances;
    while (auto* instance = *link) {
        auto root = instance->root();
        if (__atomic_load_n(&root->node->mount->retained_views, __ATOMIC_ACQUIRE)) {
            link = &instance->next;
            continue;
        }
        // Every actual view must retire, including directories retained after
        // namespace exit. A namespace publication scan alone is insufficient:
        // those old directory FDs must keep supporting relative traversal.
        root.reset();
        *link = instance->next;
        destroy(instance);
    }
}

thread::WaitQueue retirement_events;
bool retirement_pending = false;
thread::Thread* retirement_worker = nullptr;

bool start_retirement() {
    if (retirement_worker)
        return true;
    auto* created = thread::create(
        [](void*) {
            for (;;) {
                (void)retirement_events.wait(
                    [](void*) { return __atomic_load_n(&retirement_pending, __ATOMIC_ACQUIRE); },
                    nullptr);
                __atomic_store_n(&retirement_pending, false, __ATOMIC_RELEASE);
                Guard guard;
                if (guard.held)
                    collect();
            }
        },
        nullptr);
    __atomic_store_n(&retirement_worker, created, __ATOMIC_RELEASE);
    return created;
}

void reclaim_hint() {
    // Final view release can run under unrelated VFS leases. Enqueue a hint,
    // not backend IO; the collector obtains administrative ownership later.
    if (!__atomic_load_n(&retirement_worker, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&retirement_pending, true, __ATOMIC_RELEASE);
    retirement_events.wake_all();
}

// Observation IDs never authorize a mount. The caller first resolves and checks
// its exact Volume capability, then may reuse that volume's existing backing.
struct Published {
    uint64_t identity;
    long error;
};

Published filesystem(const Volume& volume) {
    unsigned disk = 0;
    while (disk < block::device_count() && block::device(disk) != volume.device)
        ++disk;
    auto* query = make<struct tunix_hardware_query>();
    if (!query)
        return {0, -TU_ENOMEM};
    query->version = TU_HARDWARE_VERSION;
    query->bytes = sizeof(*query);
    query->kind = TU_HARDWARE_PARTITION;
    uint64_t found = 0;
    long error = 0;
    do {
        if ((error = block::observation::query(*query)))
            break;
        for (unsigned i = 0; i < query->count; ++i) {
            const auto& row = query->records.partitions[i];
            if (row.disk == disk + 1 && row.number == volume.partition)
                found = row.mount_device;
        }
    } while (!found && query->count);
    destroy(query);
    return {found, error};
}

struct Handle {
    FsContext* context = nullptr;
    vfs::Path boundary;
    Volume source;
    unsigned rights = 0, allowed = 0;
    task_resource::Ticket charge;

    ~Handle() {
        release_fs_context(context);
    }
};

// The desktop receives no general purpose mount handle. Derive a temporary
// single-volume scope and use the normal backing, sync and retirement paths.
long prepare_media(Process& caller, tunix_mount_request& request, MediaAccess& access,
                   Handle& scope, vfs::File*& pin) {
    if (request.rights || request.options || request.allowed_options || request.type[0] ||
        request.source[0] || request.target[0])
        return -TU_EINVAL;
    if (auto error = vfs::get(*caller.files, request.handle, TU_RIGHT_IOCTL, pin))
        return error;
    if (auto error = claim_media(caller, *pin, access))
        return error;

    tunix_device_record partition;
    if (!devtree::lookup(access.id, partition) || partition.kind != TU_DEV_PARTITION ||
        partition.transport != TU_DISK_USB || !partition.source || !partition.unit ||
        !(partition.flags & TU_DEV_F_READY) ||
        (partition.flags & (TU_DEV_F_BUSY | TU_DEV_F_FAULT | TU_DEV_F_REMOVING)))
        return -TU_ENODEV;
    if ((access.flags & TU_STORAGE_WRITE) && !(partition.flags & TU_DEV_F_WRITABLE))
        return -TU_EROFS;
    char source[sizeof(request.source)]{};
    volume_name(source, partition.source - 1, partition.unit);
    if (auto error = resolve_volume(source, scope.source))
        return error;
    const auto& volume = scope.source;
    if (volume.disk + uint64_t(1) != partition.source || volume.partition != partition.unit ||
        volume.generation != partition.revision || volume.first != partition.first ||
        volume.sectors != partition.sectors)
        return -TU_ESTALE;

    tunix::devices::decimal(request.target, access.id);
    if (access.attachment) {
        scope.rights = TU_MOUNT_DETACH;
        request.operation = TU_MOUNT_REMOVE;
    } else {
        if (!partition.filesystem || partition.filesystem > TU_DEV_FS_FAT32)
            return -TU_ENOTSUP;
        text(request.type, tunix::devices::filesystems[partition.filesystem], sizeof(request.type));
        text(request.source, source, sizeof(request.source));
        scope.rights = TU_MOUNT_ATTACH;
        // All restrictions except RO are compulsory. Even root in a graphical
        // session cannot use this narrow ticket for executable or setuid media.
        scope.allowed = access.flags & TU_STORAGE_WRITE ? TU_MOUNT_RO : 0;
        request.operation = TU_MOUNT_ADD;
    }
    return 0;
}

long media_target(FsContext& context, const security::Credentials& credentials,
                  const MediaAccess& access, Handle& scope, const char* leaf, vfs::Path& target) {
    char directory[sizeof("/run/media/") + 10] = "/run/media/";
    tunix::devices::decimal(directory + sizeof("/run/media/") - 1, access.uid);
    auto& space = *context.mounts;
    if (auto error = vfs::namespace_resolve(space, context.root, directory, scope.boundary,
                                            &credentials, false, false))
        return error;
    auto private_directory = [&](const vfs::Path& path) {
        tunix_stat info{};
        vfs::stat(*path, info);
        return vfs::directory(*path) && info.st_uid == access.uid && !(info.st_mode & 077);
    };
    if (!private_directory(scope.boundary))
        return -TU_EACCES;
    if (auto error =
            vfs::namespace_resolve(space, scope.boundary, leaf, target, &credentials, true, false))
        return error;
    if (access.attachment) {
        if (!target.view() || target.view()->identity != access.attachment)
            return -TU_ESTALE;
        for (auto* instance = instances; instance; instance = instance->next)
            if (instance->media_attachment == access.attachment &&
                instance->volume.same(scope.source))
                return 0;
        return -TU_EPERM;
    }
    return target.view() == scope.boundary.view() && private_directory(target) ? 0 : -TU_EACCES;
}

bool live_media(Process& process, const MediaAccess& access, const Volume& volume) {
    tunix_device_record current{};
    return current_media_access(process, access) && devtree::lookup(access.id, current) &&
           current.revision == volume.generation && (current.flags & TU_DEV_F_READY) &&
           !(current.flags & (TU_DEV_F_BUSY | TU_DEV_F_FAULT | TU_DEV_F_REMOVING)) &&
           block::online(*volume.device);
}

void handle_stat(vfs::File& file, tunix_stat& output) {
    auto& handle = *static_cast<Handle*>(file.context);
    output.st_mode = TU_S_IFREG | 0400;
    output.st_nlink = 1;
    output.st_ino = vfs::namespace_identity(*handle.context->mounts);
}

void release_handle(vfs::File& file) {
    destroy(static_cast<Handle*>(file.context));
}

const vfs::Operations handle_operations{.read = nullptr,
                                        .write = nullptr,
                                        .ioctl = nullptr,
                                        .release = release_handle,
                                        .stat = handle_stat,
                                        .transferable = true,
                                        .mandatory_cloexec = true};

struct Snapshot {
    task_resource::Ticket charge;
    size_t bytes = 0;

    OwnedArray<tunix_mount_record> rows;
    OwnedArray<char> fstab;

    const char* payload() const {
        return rows.size ? reinterpret_cast<const char*>(rows.data) : fstab.data;
    }
};

void snapshot_stat(vfs::File& file, tunix_stat& output) {
    auto& snapshot = *static_cast<Snapshot*>(file.context);
    output.st_mode = TU_S_IFREG | 0400;
    output.st_nlink = 1;
    output.st_size = snapshot.bytes;
    output.st_blksize = 4096;
}

void release_snapshot(vfs::File& file) {
    destroy(static_cast<Snapshot*>(file.context));
}

long read_snapshot(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    auto& snapshot = *static_cast<Snapshot*>(file.context);
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const size_t limit = snapshot.bytes;
    const size_t amount =
        uint64_t(position) < limit ? (bytes < limit - position ? bytes : limit - position) : 0;
    const bool copied =
        !amount || transfer.out(transfer.context, 0, snapshot.payload() + position, amount);
    vfs::position_end(file, position + (copied ? amount : 0));
    return copied ? long(amount) : -TU_EFAULT;
}

const vfs::Operations snapshot_operations{.read = read_snapshot,
                                          .write = nullptr,
                                          .ioctl = nullptr,
                                          .release = release_snapshot,
                                          .stat = snapshot_stat,
                                          .mandatory_cloexec = true};

long publish(void* context, const vfs::Operations& operations, uint64_t rights,
             unsigned flags = TU_O_RDONLY) {
    auto* file = make<vfs::File>();
    if (!file) {
        vfs::File temporary{};
        temporary.context = context;
        operations.release(temporary);
        return -TU_ENOMEM;
    }
    file->context = context;
    file->flags = flags;
    file->operations = &operations;
    auto& files = *current_task()->process->files;
    vfs::Reservation reservation;
    long result = vfs::reserve_descriptors(files, 1, reservation);
    if (!result) {
        result = reservation.slots()[0];
        const vfs::Descriptor description{file, rights, true};
        if (!vfs::commit_descriptors(files, reservation, &description)) {
            vfs::cancel_descriptors(files, reservation);
            result = -TU_EIO;
        }
    }
    vfs::put(file);
    return result;
}

bool charge(task_resource::Ticket& ticket, size_t bytes) {
    return task_resource::reserve(ticket, task_resource::Kind::metadata,
                                  task_resource::Origin::user,
                                  bytes + sizeof(vfs::File)) == task_resource::Error::none;
}

// Called once under the candidate reader lease, before copying policy.
// Disk-provided lengths must fit the arithmetic and the caller's metadata budget.
char* reserve_table(void* context, size_t bytes) {
    auto& snapshot = *static_cast<Snapshot*>(context);
    const auto size = bytes ? bytes : 1;
    if (size > SIZE_MAX - sizeof(snapshot) - sizeof(vfs::File) ||
        !charge(snapshot.charge, sizeof(snapshot) + size) || !snapshot.fstab.allocate(size))
        return nullptr;
    snapshot.bytes = bytes;
    return snapshot.fstab.data;
}

// A change cursor is independent of the more expensive immutable row
// snapshot. It holds no path pins and never grants access to a mount handle.
struct MountWatch {
    task_resource::Ticket charge;
    vfs::MountNamespace* space = nullptr;
    uint64_t seen = 0;

    ~MountWatch() {
        vfs::release(space);
    }
};

MountWatch& watch_of(vfs::File& file) {
    return *static_cast<MountWatch*>(file.context);
}

long read_watch(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    if (bytes < sizeof(uint64_t))
        return -TU_EINVAL;
    auto& watch = watch_of(file);
    for (;;) {
        auto before = __atomic_load_n(&watch.seen, __ATOMIC_ACQUIRE);
        const auto current = vfs::namespace_revision(*watch.space);
        if (current == before)
            return -TU_EAGAIN;
        if (!transfer.out(transfer.context, 0, &current, sizeof(current)))
            return -TU_EFAULT;
        // A concurrent dup reader may already have acknowledged a newer
        // revision. Never move the cursor back or consume a change on fault.
        if (__atomic_compare_exchange_n(&watch.seen, &before, current, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return sizeof(current);
    }
}

const vfs::Operations watch_operations{
    .read = read_watch,
    .write = nullptr,
    .ioctl = nullptr,
    .release = [](vfs::File& f) { destroy(&watch_of(f)); },
    .ready =
        [](vfs::File& f) {
            auto& watch = watch_of(f);
            const auto seen = __atomic_load_n(&watch.seen, __ATOMIC_ACQUIRE);
            return seen != vfs::namespace_revision(*watch.space) ? unsigned(TU_POLLIN) : 0u;
        },
    .source = [](vfs::File& f) { return &vfs::namespace_changes(*watch_of(f).space); },
    .stat =
        [](vfs::File& f, tunix_stat& out) {
            out.st_ino = watch_of(f).charge.identity();
            out.st_nlink = 1;
            out.st_mode = 0400;
        },
    .mandatory_cloexec = true,
    .read_empty = true,
};

long open_watch(vfs::MountNamespace& space) {
    auto* watch = make<MountWatch>();
    if (!watch)
        return -TU_ENOMEM;
    if (!charge(watch->charge, sizeof(*watch))) {
        destroy(watch);
        return -TU_ENOMEM;
    }
    watch->charge.commit();
    vfs::retain(space);
    watch->space = &space;
    watch->seen = vfs::namespace_revision(space);
    return publish(watch, watch_operations, TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT,
                   TU_O_RDONLY | TU_O_NONBLOCK);
}

long snapshot(FsContext& fs) {
    unsigned capacity;
    if (auto error = vfs::namespace_snapshot(*fs.mounts, nullptr, 0, capacity))
        return error;
    Snapshot* data;
    unsigned count;
    for (;;) {
        data = make<Snapshot>();
        if (!data)
            return -TU_ENOMEM;
        const auto payload = size_t(capacity) * sizeof(tunix_mount_record);
        if (!charge(data->charge, sizeof(*data) + payload) || !data->rows.allocate(capacity)) {
            destroy(data);
            return -TU_ENOMEM;
        }
        const auto error = vfs::namespace_snapshot(*fs.mounts, data->rows.data, capacity, count);
        if (!error)
            break;
        destroy(data);
        if (error != -TU_EAGAIN)
            return error;
        capacity = count;
    }
    for (unsigned i = 0; i < count; ++i)
        if (!data->rows[i].source[0])
            text(data->rows[i].source, data->rows[i].type, sizeof(data->rows[i].source));
    data->bytes = count * sizeof(tunix_mount_record);
    return publish(data, snapshot_operations, TU_RIGHT_READ | TU_RIGHT_STAT);
}

// Called under mount administration; no namespace lock spans the checker's IO.
long boot_control(Process& process, const tunix_mount_request& request) {
    if ((request.handle != -1 &&
         (request.operation != TU_MOUNT_BOOT_FSTAB || request.handle < 0)) ||
        request.rights || request.allowed_options ||
        (request.options && request.operation != TU_MOUNT_BOOT_ACTIVATE))
        return -TU_EINVAL;
    if (!may_administer_machine(process) ||
        active_service_role(process) != service_image::Role::init)
        return -TU_EPERM;
    const bool root = equal(request.target, "/");
    if ((!root && request.target[0]) || (!root && request.operation != TU_MOUNT_BOOT_CHECK_FD) ||
        (request.type[0] && (request.operation != TU_MOUNT_BOOT_ACTIVATE ||
                             (!equal(request.type, "ext4") && !equal(request.type, "ext2")))))
        return -TU_EINVAL;
    unsigned number = 0;
    const auto* candidate = root ? vfs::boot_root_candidate(number) : nullptr;
#if TUNIX_ROOT_DISK
    if (root) {
        char source[sizeof(request.source)];
        if (!memory::boot_information().root_source(source, sizeof(source)))
            return -TU_EINVAL;
#if TUNIX_HARDWARE_SURVEY
        constexpr char prefix[] = "PARTUUID=";
        if (__builtin_memcmp(source, prefix, sizeof(prefix) - 1))
            return -TU_EINVAL;
#endif
        if (*source) {
            Volume located;
            if (auto error = resolve_volume(source, located)) {
                if constexpr (TUNIX_HARDWARE_SURVEY)
                    KLOG(error, "root", "boot selector lookup failed operation=%u errno=%u",
                         uint64_t(request.operation), uint64_t(-error));
                return error;
            }
#if TUNIX_NVME_PERSIST_TEST
            // The physical profile owns only its board-reviewed write window.
            if (candidate != located.device || number != located.partition)
                return -TU_EXDEV;
#endif
            candidate = located.device;
            number = located.partition;
        }
    }
#endif
    static bool activated = false; // Serialized by administration.
    if (root && (!candidate || activated))
        return candidate ? -TU_EBUSY : -TU_ENODEV;
    if (request.operation == TU_MOUNT_BOOT_PREVIEW_FD)
        return request.source[0] ? -TU_EINVAL : open_boot_preview(*candidate, number);
    if (request.operation == TU_MOUNT_BOOT_FSTAB) {
        if (request.source[0])
            return -TU_EINVAL;
        auto* data = make<Snapshot>();
        if (!data)
            return -TU_ENOMEM;
        const auto error =
            read_boot_fstab(*candidate, number, request.handle, {data, reserve_table});
        if (error) {
            if constexpr (TUNIX_HARDWARE_SURVEY)
                KLOG(error, "root", "fstab probe failed disk=%u partition=%u errno=%u",
                     uint64_t(candidate->index), uint64_t(number), uint64_t(-error));
            destroy(data);
            return error;
        }
        return publish(data, snapshot_operations, TU_RIGHT_READ | TU_RIGHT_STAT);
    }
    Volume volume;
    if (request.source[0]) {
        if (auto error = resolve_volume(request.source, volume))
            return error;
        if (root && (volume.device != candidate || volume.partition != number))
            return -TU_EXDEV;
    } else if (!root || request.operation != TU_MOUNT_BOOT_ACTIVATE)
        return -TU_EINVAL;
    if (request.operation == TU_MOUNT_BOOT_CHECK_FD) {
        const auto result = open_boot_check_partition(volume);
        if constexpr (TUNIX_HARDWARE_SURVEY)
            if (result < 0)
                KLOG(error, "root", "checker descriptor failed disk=%u partition=%u errno=%u",
                     uint64_t(volume.device->index), uint64_t(volume.partition), uint64_t(-result));
        return result;
    }
    // The signed init does this before launching services. Replace its
    // context under the image gate; any retained old paths stay embedded.
    if (!vfs::lock(process.image_lock))
        return -TU_EINTR;

    struct Unlock {
        Process& p;

        ~Unlock() {
            p.image_lock.unlock();
        }
    } unlock{process};

    if (__atomic_load_n(&process.task_count, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    storage::Administration media(*candidate);
    if (!media.held)
        return -TU_EINTR;
    if (volume.device && volume.generation != storage::revision(*candidate))
        return -TU_ESTALE;
    auto* context = create_fs_context();
    if (!context)
        return -TU_ENOMEM;
    if (auto error = vfs::activate_boot_root(*candidate, number, request.options,
                                             equal(request.type, "ext4"))) {
        if constexpr (TUNIX_HARDWARE_SURVEY)
            KLOG(error, "root", "activation failed disk=%u partition=%u errno=%u",
                 uint64_t(candidate->index), uint64_t(number), uint64_t(-error));
        release_fs_context(context);
        return error;
    }
    context->mounts = vfs::acquire_boot_namespace();
    context->cwd = context->root = vfs::namespace_root(*context->mounts);
    auto* old = process.filesystem;
    context->creation_mask = old->creation_mask;
    process.filesystem = context;
    release_fs_context(old);
    activated = true;
    return 0;
}
}

long mount_control(uintptr_t address) {
    auto& process = *current_task()->process;
    tunix_mount_request request;
    if (!copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TU_MOUNT_VERSION || request.bytes != sizeof(request) ||
        request.reserved || request.operation > TU_MOUNT_WATCH ||
        request.rights & ~TU_MOUNT_RIGHTS ||
        (request.operation != TU_MOUNT_CHECK &&
         (request.allowed_options & ~(unsigned(TU_MOUNT_OPTIONS) | TU_MOUNT_ALLOW_JOURNAL))) ||
        !terminated(request.source) || !terminated(request.type) || !terminated(request.target))
        return -TU_EINVAL;
    vfs::File* pin = nullptr;

    struct Drop {
        vfs::File*& value;

        ~Drop() {
            vfs::put(value);
        }
    } drop{pin};

    if (request.operation == TU_MOUNT_SNAPSHOT || request.operation == TU_MOUNT_WATCH ||
        request.operation == TU_MOUNT_SYNC || request.operation == TU_MOUNT_SYNCFS) {
        if (request.rights || request.allowed_options || request.options || request.source[0] ||
            request.type[0] || request.target[0])
            return -TU_EINVAL;
        // No mount administration or descriptor table lock may span a device
        // wait. A descriptor pins its own backing even across view changes.
        if (request.operation == TU_MOUNT_SYNCFS) {
            vfs::Descriptor descriptor;
            if (auto e =
                    vfs::pin_description(*process.files, request.handle, TU_RIGHT_SYNC, descriptor))
                return e;
            pin = descriptor.file;
            if (!pin->node || !pin->node->mount)
                return -TU_EINVAL;
            auto* backing = pin->node->mount;
            if (backing->read_only)
                return 0;
            auto flush = backing->filesystem->sync_backing;
            return flush ? flush(*pin->node, pin) : -TU_ENOTSUP;
        }
        if (request.handle != -1)
            return -TU_EINVAL;
        if (request.operation == TU_MOUNT_SYNC)
            return capability_mode(process) ? -TU_EPERM
                                            : vfs::namespace_sync(*process.filesystem->mounts);
        if (request.operation == TU_MOUNT_WATCH)
            return open_watch(*process.filesystem->mounts);
        return snapshot(*process.filesystem);
    }
    Guard administrative;
    if (!administrative.held)
        return -TU_EINTR;
    collect();
    MediaAccess access{};
    Handle media_scope;
    const bool media = request.operation == TU_MOUNT_MEDIA;
    if (media) {
        if (auto error = prepare_media(process, request, access, media_scope, pin))
            return error;
    }
    const bool modern = equal(request.type, "ext4");
    const auto journal = request.options & TU_MOUNT_JOURNAL_OPTIONS;
    const auto data = journal & TU_MOUNT_DATA_MASK;
    if (journal && (!modern || (journal & TU_MOUNT_FAST_MASK) == TU_MOUNT_FAST_MASK ||
                    ((journal & TU_MOUNT_FAST_COMMIT) && data == TU_MOUNT_DATA_JOURNAL)))
        return -TU_EINVAL;
    if (request.operation >= TU_MOUNT_BOOT_CHECK_FD)
        return boot_control(process, request);
    Handle* parent = nullptr;
    uint64_t outer = TU_RIGHT_ALL;
    if (request.operation == TU_MOUNT_OPEN) {
        if (request.handle != -1 || request.type[0] || request.options)
            return -TU_EINVAL;
        if (!may_administer_machine(process))
            return -TU_EPERM;
    } else if (media) {
        parent = &media_scope;
    } else {
        vfs::Descriptor descriptor;
        if (auto error =
                vfs::pin_description(*process.files, request.handle, TU_RIGHT_IOCTL, descriptor))
            return error;
        pin = descriptor.file;
        outer = descriptor.rights;
        if (pin->operations != &handle_operations)
            return -TU_EINVAL;
        parent = static_cast<Handle*>(pin->context);
    }
    const unsigned required =
        request.operation == TU_MOUNT_NARROW ? TU_MOUNT_DELEGATE
        : (request.operation == TU_MOUNT_ADD || request.operation == TU_MOUNT_CHECK)
            ? TU_MOUNT_ATTACH
        : request.operation == TU_MOUNT_REMOVE ? TU_MOUNT_DETACH
                                               : 0;
    if (parent && (required & ~parent->rights))
        return -TU_EPERM;
    FsContext& context = parent && !media ? *parent->context : *process.filesystem;
    vfs::Path target;
    if (!request.target[0])
        return -TU_EINVAL;
    security::Credentials credentials;
    {
        LockedIrq authority(process.authority_lock);
        credentials = process.credentials;
    }
    auto error =
        media ? media_target(context, credentials, access, media_scope, request.target, target)
              : vfs::namespace_resolve(*context.mounts, context.root, request.target, target,
                                       &credentials, false);
    if (error)
        return error;
    if (!vfs::directory(*target))
        return -TU_ENOTDIR;
    if (parent && !vfs::namespace_beneath(*context.mounts, parent->boundary, target))
        return -TU_EPERM;
    if (request.operation == TU_MOUNT_OPEN || request.operation == TU_MOUNT_NARROW) {
        if (request.type[0] || request.options ||
            (parent &&
             ((request.rights & ~parent->rights) || (request.allowed_options & ~parent->allowed))))
            return -TU_EPERM;
        Volume source = parent ? parent->source : Volume{};
        if (request.source[0]) {
            Volume selected;
            if ((error = resolve_volume(request.source, selected, &source)))
                return error;
            if (source.device && !source.same(selected))
                return -TU_EPERM;
            source = selected;
        }
        auto* handle = make<Handle>();
        if (!handle)
            return -TU_ENOMEM;
        if (!charge(handle->charge, sizeof(*handle))) {
            destroy(handle);
            return -TU_ENOMEM;
        }
        // Capture the filesystem context independently of future process entry.
        auto* captured = create_fs_context();
        if (!captured) {
            destroy(handle);
            return -TU_ENOMEM;
        }
        captured->mounts = context.mounts;
        vfs::retain(*captured->mounts);
        captured->root = context.root;
        captured->cwd = target;
        handle->context = captured;
        handle->boundary = target;
        handle->source = source;
        handle->rights = request.rights;
        handle->allowed = request.allowed_options;
        return publish(handle, handle_operations, outer);
    }
    if (request.rights || (request.allowed_options && request.operation != TU_MOUNT_CHECK))
        return -TU_EINVAL;
    if (request.operation == TU_MOUNT_REMOVE) {
        if (request.type[0] || request.source[0] || request.options)
            return -TU_EINVAL;
        auto* backing = target->node->mount;
        if (parent->source.device) {
            const auto permitted = filesystem(parent->source);
            if (permitted.error)
                return permitted.error;
            if (!permitted.identity || permitted.identity != backing->device)
                return -TU_EPERM;
        }
        if (!target.view() || target.get() != target.view()->root)
            return -TU_EINVAL;
        // Synchronization may sleep. Revalidation/busy checks and atomic detach
        // follow it; no topology lease spans the device wait.
        // A user provider may itself need mount administration. Dirty pages
        // retain a busy view until provider completion. Never wait on that
        // process under the global administration mutex.
        if (!backing->filesystem->deferred && backing->filesystem->sync_backing)
            if ((error = backing->filesystem->sync_backing(*target->node, nullptr)))
                return error;
        if (media && !live_media(process, access, parent->source))
            return -TU_ESTALE;
        error = vfs::namespace_unmount(*context.mounts, target, parent->boundary);
        target.reset();
        if (!error) {
            for (auto* instance = instances; instance; instance = instance->next)
                if (instance->root()->node->mount == backing) {
                    devtree::mount_changed(*instance->volume.device, instance->volume.partition);
                    break;
                }
            collect();
        }
        return error;
    }
    Volume volume;
    if (media)
        volume = parent->source;
    else if ((error = resolve_volume(request.source, volume, &parent->source)))
        return error;
    if (parent->source.device && !parent->source.same(volume))
        return -TU_EPERM;
    // Close the table-probe -> retained-backing admission race with layout
    // commits. A mounted instance then supplies its own media lease.
    storage::Administration storage_admission(*volume.device);
    if (!storage_admission.held)
        return -TU_EINTR;
    if (volume.generation != storage::revision(*volume.device))
        return -TU_ESTALE;
    const auto observed = filesystem(volume);
    if (observed.error)
        return observed.error;
    if (request.operation == TU_MOUNT_CHECK) {
        if (!target.view() || target.get() != target.view()->root ||
            observed.identity != target->node->mount->device ||
            !equal(target->node->mount->filesystem->name,
                   equal(request.type, "vfat") ? "fat32" : request.type))
            return -TU_EXDEV;
        const auto effective = vfs::mount_information_flags(vfs::mount_restrictions(target)) |
                               target->node->mount->filesystem_options;
        return ((effective ^ request.options) & request.allowed_options) ? -TU_EINVAL : 0;
    }
    if (journal && !(parent->allowed & TU_MOUNT_ALLOW_JOURNAL))
        return -TU_EPERM;
    const auto format = modern ? ext2::Format::ext4 : ext2::Format::ext2;
    const unsigned options = request.options | (TU_MOUNT_OPTIONS & ~parent->allowed);
    const bool fat = equal(request.type, "fat32") || equal(request.type, "vfat");
    if (!fat && !modern && !equal(request.type, "ext2"))
        return -TU_ENODEV;
    const auto existing = observed.identity;
    auto root = existing ? vfs::namespace_backing(existing) : vfs::Path{};
    for (auto* instance = instances; instance; instance = instance->next)
        if (instance->volume.same(volume)) {
            root = instance->root();
            break;
        }
    if (media && (existing || root))
        return -TU_EBUSY;
    Instance* prepared = nullptr;
    if (root) {
        if (!equal(root->node->mount->filesystem->name, fat ? "fat32" : request.type))
            return -TU_EINVAL;
        // A view may inherit, but never silently change or contradict,
        // the journal policy of a previously published backing.
        const auto effective = root->node->mount->filesystem_options;
        const unsigned fields[]{TU_MOUNT_DATA_MASK, TU_MOUNT_FAST_MASK, TU_MOUNT_COMMIT_MASK};
        for (auto mask : fields)
            if ((journal & mask) && ((journal ^ effective) & mask))
                return -TU_EINVAL;
        if (!(options & TU_MOUNT_RO) && root->node->mount->read_only)
            return -TU_EROFS;
    } else {
        if (!start_retirement())
            return -TU_ENOMEM;
        prepared = make<Instance>();
        if (!prepared)
            return -TU_ENOMEM;
        prepared->volume = volume;
        prepared->fat = fat;
        const bool writable = !(options & TU_MOUNT_RO);
        error = fat ? (writable ? prepared->fat32.open_writable(*volume.device, volume.partition)
                                : prepared->fat32.open_readonly(*volume.device, volume.partition))
                    : (writable ? prepared->ext2.open_writable(*volume.device, volume.partition,
                                                               false, format, options)
                                : prepared->ext2.open_readonly(*volume.device, volume.partition,
                                                               false, format, options));
        if (error) {
            destroy(prepared);
            return error;
        }
        root = prepared->root();
        root->node->mount->view_retired = reclaim_hint;
    }
    vfs::Path attached;
    if (media && !live_media(process, access, volume))
        error = -TU_ESTALE;
    else
        error = vfs::namespace_attach(*context.mounts, target, root, attached,
                                      vfs::mount_policy_flags(options), parent->boundary);
    if (!error)
        devtree::mount_changed(*volume.device, volume.partition);
    if (prepared) {
        if (!error) {
            if (media)
                prepared->media_attachment = attached.view()->identity;
            prepared->next = instances;
            instances = prepared;
        } else {
            root.reset();
            destroy(prepared);
        }
    }
    return error;
}
}
