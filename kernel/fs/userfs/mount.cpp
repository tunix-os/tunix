// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include "../../proc/user_internal.hpp"

namespace kernel::userfs {
namespace {
SpinLock registry;

bool same_user(const security::Credentials& credentials, uint32_t uid) {
    auto& user = credentials.user;
    return user.real == uid && user.effective == uid && user.saved == uid;
}

// The mounting program can fork before serving (libfuse daemonization).
// First MAP binds the channel to exactly one process image. A fork after that
// gets closed mappings and cannot drive the inherited descriptor.
long bind(Volume& v, user::Process& p, unsigned op) {
    if (__atomic_load_n(&v.provider, __ATOMIC_ACQUIRE))
        return v.provider == p.incarnation && v.image == p.image_epoch ? 0 : -TU_EPERM;
    if (op != TU_UF_MAP && op != TU_UF_DETACH)
        return -TU_EPERM;
    if (!same_user(user::credentials(p), v.uid) ||
        v.namespace_id != vfs::namespace_identity(*p.filesystem->mounts))
        return -TU_EPERM;
    LockedIrq guard(registry);
    if (v.provider)
        return v.provider == p.incarnation && v.image == p.image_epoch ? 0 : -TU_EPERM;
    v.owner = &p;
    v.next = p.providers;
    if (v.next)
        v.next->previous = &v;
    p.providers = &v;
    v.image = p.image_epoch;
    __atomic_store_n(&v.provider, p.incarnation, __ATOMIC_RELEASE);
    return 0;
}

void unlist(Volume& v) {
    if (!v.owner)
        return;
    (v.previous ? v.previous->next : v.owner->providers) = v.next;
    if (v.next)
        v.next->previous = v.previous;
    v.owner = nullptr;
}

// Only called at final endpoint release or after the final serving thread has
// left the image. No worker may still be copying through a slot.
void retire(Volume& v) {
    Guard guard(v.lifecycle);
    disconnect(v);
    if ((v.options.flags & TU_UF_AUTO_UNMOUNT) && !v.detached)
        vfs::namespace_retire_backing(v.mount);
    retire_cache(v);
    destroy_slots(v);
}

Volume& connection(vfs::File& f) {
    return *static_cast<Volume*>(f.context);
}

const vfs::Operations endpoint{.read = nullptr,
                               .write = nullptr,
                               .ioctl = nullptr,
                               .release =
                                   [](vfs::File& f) {
                                       auto& v = connection(f);
                                       {
                                           LockedIrq guard(registry);
                                           unlist(v);
                                       }
                                       retire(v);
                                       vfs::release(&v.mount);
                                   },
                               .ready = [](vfs::File& f) -> unsigned {
                                   auto& v = connection(f);
                                   if (disconnected(v))
                                       return TU_POLLERR | TU_POLLHUP;
                                   return __atomic_load_n(&v.channel.ready, __ATOMIC_ACQUIRE)
                                              ? TU_POLLIN
                                              : 0;
                               },
                               .source = [](vfs::File& f) { return &connection(f).channel.poll; },
                               .stat =
                                   [](vfs::File& f, tunix_stat& result) {
                                       result.st_mode = TU_S_IFCHR | 0600;
                                       result.st_nlink = 1;
                                       result.st_ino = connection(f).mount.device;
                                   },
                               .close_last = [](vfs::File& f) { stop(connection(f).channel); },
                               .mandatory_cloexec = true};

struct Pin {
    vfs::File* file = nullptr;

    ~Pin() {
        if (file)
            vfs::put(file);
    }
};

long attach(user::Process& p, vfs::File& directory, tunix_userfs_options options) {
    if (options.version != TU_UF_VERSION ||
        (options.flags &
         ~(TU_UF_READONLY | TU_UF_ALLOW_OTHER | TU_UF_WRITEBACK | TU_UF_AUTO_UNMOUNT)) ||
        options.max_pages > UINT16_MAX || (options.max_read && options.max_read < page))
        return -TU_EINVAL;
    // Linux FUSE's default maximum is 1 MiB. The provider may negotiate a
    // smaller exchange or request larger windows up to INIT's u16 page count.
    if (!options.max_pages)
        options.max_pages = 1024 * 1024 / page;
    const auto credentials = user::credentials(p);
    const auto uid = credentials.user.effective;
    if (!same_user(credentials, uid) || (uid && (options.flags & TU_UF_ALLOW_OTHER)))
        return -TU_EPERM;
    auto& target = directory.entry;
    if (!target || !target.view() || !vfs::directory(*target))
        return -TU_ENOTDIR;
    if (!vfs::permitted(*target->node, credentials, 3))
        return -TU_EACCES;
    auto& fs = *p.filesystem;
    if (!vfs::namespace_beneath(*fs.mounts, fs.root, target))
        return -TU_EPERM;
    auto* v = create<Volume>(sizeof(Volume) + sizeof(vfs::File));
    if (!v)
        return -TU_ENOMEM;
    v->mount.filesystem = &filesystem;
    v->mount.device = vfs::new_filesystem_identity();
    // A VM writeback selection can transiently outlive its dirty inode.
    v->budget.destroy = [](cache::Object* o) { destroy(static_cast<Volume*>(o->context)); };
    v->mount.destroy = [](vfs::Mount* m) { cache::release(&volume(*m).budget); };
    v->mount.publication_changed = publication_changed;
    v->mount.read_only = options.flags & TU_UF_READONLY;
    v->options = options;
    v->namespace_id = vfs::namespace_identity(*fs.mounts);
    v->uid = uid;
    v->gid = credentials.group.effective;
    v->channel.ready = true;
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        destroy(v);
        return -TU_ENOMEM;
    }
    auto* channel = new (storage) vfs::File{};
    channel->operations = &endpoint;
    channel->context = v;
    channel->flags = TU_O_RDWR;
    Pin pin{channel};
    if (!v->mount.device)
        return -TU_EOVERFLOW;
    vfs::Path root, attached;
    if (auto error = make_root(*v, root))
        return error;
    unsigned restrictions = vfs::mount_nosuid | vfs::mount_nodev | vfs::mount_noexec;
    if (v->mount.read_only)
        restrictions |= vfs::mount_readonly;
    if (auto error =
            vfs::namespace_attach(*fs.mounts, target, root, attached, restrictions, fs.root))
        return error;
    auto fd = vfs::install_reference(*p.files, *channel, true,
                                     TU_RIGHT_STAT | TU_RIGHT_IOCTL | TU_RIGHT_POLL);
    if (fd < 0)
        vfs::namespace_retire_backing(v->mount);
    return fd;
}

long unmount(user::Process& p, uintptr_t address, size_t size, bool abort) {
    if (!size || size > TU_PATH_MAX)
        return -TU_EINVAL;
    auto* path = static_cast<char*>(memory::allocate(size));
    if (!path)
        return -TU_ENOMEM;

    struct Cleanup {
        char* name;

        ~Cleanup() {
            memory::deallocate(name);
        }
    } cleanup{path};

    if (!user::copy_from(*p.space, path, address, size))
        return -TU_EFAULT;
    if (path[size - 1] || !path[0])
        return -TU_EINVAL;
    while (size > 2 && path[size - 2] == '/')
        path[--size - 1] = 0;
    auto& fs = *p.filesystem;
    auto creds = user::credentials(p);
    vfs::Path location, base;
    {
        LockedIrq guard(fs.lock);
        base = fs.cwd;
    }
    if (auto error = vfs::namespace_resolve(*fs.mounts, base, path, location, &creds, false, false))
        return error;
    auto& mount = *location->node->mount;
    if (mount.filesystem != &filesystem || location.get() != mount.root)
        return -TU_EINVAL;
    if (!same_user(creds, volume(mount).uid) && !same_user(creds, 0))
        return -TU_EPERM;
    if (abort) {
        if (!vfs::namespace_beneath(*fs.mounts, fs.root, location))
            return -TU_EPERM;
        auto& v = volume(mount);
        if (v.namespace_id != vfs::namespace_identity(*fs.mounts) && !same_user(creds, 0))
            return -TU_EPERM;
        disconnect(v);
        vfs::namespace_retire_backing(mount);
        return 0;
    }
    return vfs::namespace_unmount(*fs.mounts, location, fs.root);
}
}

void retire_process(user::Process& p) {
    for (;;) {
        Volume* v;
        {
            LockedIrq guard(registry);
            if (!(v = p.providers))
                return;
            vfs::retain(v->mount);
            unlist(*v);
        }
        retire(*v);
        vfs::release(&v->mount);
    }
}

long control(unsigned op, int fd, uintptr_t arg, uint64_t size) {
    auto& p = *user::current_task()->process;
    if (op == TU_UF_MOUNT || op == TU_UF_UNMOUNT || op == TU_UF_ABORT) {
        if (user::capability_mode(p))
            return -TU_EPERM;
        if (op != TU_UF_MOUNT)
            return fd == -1 ? unmount(p, arg, size, op == TU_UF_ABORT) : -TU_EINVAL;
        tunix_userfs_options options;
        if (size != sizeof(options))
            return -TU_EINVAL;
        if (!user::copy_from(*p.space, &options, arg, size))
            return -TU_EFAULT;
        Pin dir;
        if (auto error = vfs::get(*p.files, fd, TU_RIGHT_LOOKUP | TU_RIGHT_STAT, dir.file))
            return error;
        return attach(p, *dir.file, options);
    }
    Pin pin;
    if (auto error = vfs::get(*p.files, fd, TU_RIGHT_IOCTL, pin.file))
        return error;
    if (pin.file->operations != &endpoint)
        return -TU_EBADF;
    auto& v = connection(*pin.file);
    if (auto error = bind(v, p, op))
        return error;
    if (op == TU_UF_DETACH && !arg && !size) {
        disconnect(v);
        vfs::namespace_retire_backing(v.mount);
        return 0;
    }
    return exchange(v, p, op, arg, size);
}
}
