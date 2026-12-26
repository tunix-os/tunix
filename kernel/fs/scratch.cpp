// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "managed.hpp"
#include "pageable_file.hpp"
#include "../ipc/funded.hpp"
#include <kernel/clock.hpp>
#include <kernel/ipc.hpp>
#include <kernel/memory.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/task_resources.hpp>
#include <new>

// Private volatile directories. Only names and inode metadata are wired.
// Byte I/O, resize, mapping, compression and owner accounting all use the
// same VM objects as memfd. There is no host pathname or block device.
namespace kernel::vfs {
namespace scratch {
struct Backing : Mount {
    task_resource::Ticket charge;
    uint64_t next = 1;
};

struct Inode : Node {
    task_resource::Ticket charge;
    thread::Mutex metadata;
    user::SharedObject* object = nullptr;
    tunix_timespec access{}, modified{}, changed{};
};

struct Name : managed::Entry {
    task_resource::Ticket charge;
};

// Charge the platform metadata budget as well as the allocating workload.
// Retained names, deleted-but-open files and hard links keep their charges.
template <class T> T* make(size_t tail = 0) {
    task_resource::Ticket ticket;
    if (task_resource::reserve(ticket, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(T) + tail) != task_resource::Error::none)
        return nullptr;
    auto* storage = ipc::funded::allocate(sizeof(T) + tail, alignof(T));
    if (!storage)
        return nullptr;
    auto* value = new (storage) T{};
    value->charge = static_cast<task_resource::Ticket&&>(ticket);
    value->charge.commit();
    return value;
}

template <class T> void drop(T* value) {
    value->charge.retire();
    value->~T();
    ipc::funded::deallocate(value);
}

tunix_timespec now() {
    uint64_t time;
    if (!clock::realtime(time))
        return {};
    return {int64_t(time / 1000000000), int64_t(time % 1000000000)};
}

void modified(Node& node) {
    managed::Lock lock(node.metadata_lock);
    auto& inode = static_cast<Inode&>(node);
    inode.changed = inode.modified = now();
}

user::SharedObject& pages(File& file) {
    return *static_cast<Inode&>(*file.node).object;
}

constexpr auto regular = [] {
    constexpr auto io = pageable_file<pages>();
    auto ops = io;
    ops.truncate = [](File& file, uint64_t bytes, FileSizeLimit& limit) {
        const auto result = user::resize_shared(pages(file), bytes, &limit);
        if (!result)
            modified(*file.node);
        return result;
    };
    ops.write = [](File& file, Transfer& transfer, size_t count) {
        const auto result = pageable_file<pages>().write(file, transfer, count);
        if (result > 0)
            modified(*file.node);
        return result;
    };
    ops.write_at = [](File& file, Transfer& transfer, size_t count, uint64_t offset) {
        const auto result = pageable_file<pages>().write_at(file, transfer, count, offset);
        if (result > 0)
            modified(*file.node);
        return result;
    };
    ops.append_at_end = [](File& file, Transfer& transfer, size_t count) {
        uint64_t cursor = 0;
        const auto result = user::shared_io(pages(file), transfer, count, cursor, true, true);
        if (result > 0)
            modified(*file.node);
        return result;
    };
    return ops;
}();

constexpr Operations other{.read = nullptr,
                           .write = nullptr,
                           .ioctl = nullptr,
                           .release = nullptr,
                           .sync = [](File&, SyncIntent) { return 0L; }};

Dentry* entry(const char* name, Dentry* parent, Node& node) {
    auto* value = make<Name>();
    if (!value)
        return nullptr;
    managed::prepare(*value, name, parent, node);
    value->entry.destroy = [](Dentry* item) {
        static_assert(offsetof(managed::Entry, entry) == 0);
        drop(static_cast<Name*>(reinterpret_cast<managed::Entry*>(item)));
    };
    return &value->entry;
}

// The unpublished root and the VFS mutation writer serialize inode numbers.
// Keep directory storage and symlink strings off ordinary file inodes.
long inode(Backing& mount, unsigned mode, unsigned uid, unsigned gid, const char* target,
           Inode*& out) {
    if (!mount.next)
        return -TU_ENOSPC;
    const auto kind = mode & TU_S_IFMT;
    size_t length = 0;
    if (kind == TU_S_IFLNK) {
        if (!target || !*target)
            return -TU_ENOENT;
        while (target[length])
            ++length;
    } else if (kind != TU_S_IFDIR && kind != TU_S_IFREG && kind != TU_S_IFIFO &&
               kind != TU_S_IFSOCK)
        return -TU_ENOTSUP;
    static_assert(alignof(Inode) >= alignof(Directory));
    auto* item = make<Inode>(kind == TU_S_IFDIR ? sizeof(Directory) : length);
    if (!item)
        return -TU_ENOMEM;
    item->mode = mode;
    item->uid = uid;
    item->gid = gid;
    item->metadata_lock = &item->metadata;
    item->access = item->modified = item->changed = now();
    item->operations = &other;
    if (kind == TU_S_IFREG) {
        long error;
        item->object = user::create_shared(0, uid, error, true, true);
        if (!item->object) {
            drop(item);
            return error;
        }
        item->operations = &regular;
    } else if (kind == TU_S_IFDIR)
        item->children = new (item + 1) Directory{};
    else if (kind == TU_S_IFIFO)
        item->operations = &ipc::fifo_operations;
    else if (kind == TU_S_IFLNK) {
        item->bytes = length;
        item->data = static_cast<const uint8_t*>(
            __builtin_memcpy(static_cast<void*>(item + 1), target, length));
    }
    item->destroy = [](Node* node) {
        auto* self = static_cast<Inode*>(node);
        if (self->object)
            user::release_shared(*self->object);
        if (self->children)
            self->children->~Directory();
        drop(self);
    };
    retain(mount);
    item->mount = &mount;
    item->inode = mount.next++;
    out = item;
    return 0;
}

// All callbacks run under the caller's ancestry lease. In particular,
// rename must not reacquire the same topology writer as the VFS.
long link(Dentry& parent, const char* name, Node& node, Path& result) {
    auto& children = *parent.node->children;
    managed::Lock lock(&children.lock);
    if (!parent.linked || managed::find(children, name))
        return !parent.linked ? -TU_ENOENT : -TU_EEXIST;
    if (!managed::room(children) || node.links == UINT64_MAX)
        return -TU_ENOSPC;
    if (directory(node) && node.links)
        return -TU_EPERM;
    auto* created = entry(name, &parent, node);
    if (!created)
        return -TU_ENOMEM;
    if (directory(node))
        managed::links(*parent.node, 1);
    managed::links(node, directory(node) ? 2 : 1);
    managed::insert(children, *created);
    result = Path(created); // The initial reference belongs to the directory.
    modified(*parent.node);
    return 0;
}

long create(Dentry& parent, const char* name, uint32_t mode, uint32_t uid, uint32_t gid,
            unsigned mask, const char* target, Path& result) {
    Inode* made;
    if ((mode & TU_S_IFMT) != TU_S_IFLNK)
        mode &= ~(mask & 0777);
    if (auto error =
            inode(static_cast<Backing&>(*parent.node->mount), mode, uid, gid, target, made))
        return error;
    const auto error = link(parent, name, *made, result);
    release(made);
    return error;
}

long unlink(Dentry& parent, Dentry& victim, bool dir) {
    if (dir && victim.node->children->cookies.count())
        return -TU_ENOTEMPTY;
    auto& children = *parent.node->children;
    if (children.revision == UINT64_MAX)
        return -TU_EOVERFLOW;
    managed::remove(children, victim);
    managed::links(*victim.node, -1, dir);
    if (dir)
        managed::links(*parent.node, -1);
    release(&victim);
    modified(*parent.node);
    return 0;
}

long rename(Dentry& entry, Dentry& parent, const char* name, Dentry* victim) {
    if (victim && victim->node == entry.node)
        return 0;
    auto* previous = entry.parent->node;
    if (auto error =
            managed::rename_locked(Path(entry.parent), entry.name, Path(&parent), name, false))
        return error;
    modified(*previous);
    if (previous != parent.node)
        modified(*parent.node);
    return 0;
}

long attributes(Node& node, const Attributes& change) {
    managed::Lock lock(node.metadata_lock);
    auto& inode = static_cast<Inode&>(node);
    if (change.fields & Attributes::mode_bit) {
        if ((node.mode & TU_S_IFMT) == TU_S_IFLNK)
            return -TU_ENOTSUP;
        node.mode = (node.mode & TU_S_IFMT) | (change.mode & 07777);
    }
    if (change.fields & Attributes::owner_bit) {
        if (change.uid != UINT32_MAX)
            node.uid = change.uid;
        if (change.gid != UINT32_MAX)
            node.gid = change.gid;
        if (!directory(node))
            node.mode &= ~06000;
    }
    inode.changed = now();
    if (change.fields & Attributes::times_bit) {
        if (!(change.fields & Attributes::atime_omit))
            inode.access = change.atime;
        if (!(change.fields & Attributes::mtime_omit))
            inode.modified = change.mtime;
    }
    return 0;
}

// No user walk remains once the last retained MountView is gone. The tree
// owns its links and each link retains its parent. Unwind leaves first with
// no allocation or recursion, including after the worker died abruptly.
void drain(Mount& mount) {
    auto* current = mount.root;
    while (current) {
        if (auto* directory = current->node->children) {
            if (auto* first = directory->cookies.lower_bound(0)) {
                current = static_cast<Dentry*>(first->object);
                continue;
            }
        }
        if (current == mount.root)
            break;
        auto* parent = current->parent;
        managed::remove(*parent->node->children, *current);
        release(current);
        current = parent;
    }
}

constexpr Mutations changes{create, unlink, link, rename, attributes};
constexpr auto filesystem = [] {
    Filesystem fs{"scratch", managed::lookup, managed::enumerate, true, false};
    fs.mutations = &changes;
    fs.entry_identity = true;
    fs.readlink = [](const Node& node, char* target, size_t available) -> long {
        if (node.bytes > available)
            return -TU_ENAMETOOLONG;
        __builtin_memcpy(target, node.data, node.bytes);
        return long(node.bytes);
    };
    fs.metadata = [](const Node& node, tunix_stat& result) {
        const auto& inode = static_cast<const Inode&>(node);
        result.st_atim = inode.access;
        result.st_mtim = inode.modified;
        result.st_ctim = inode.changed;
        if (inode.object) {
            result.st_size = int64_t(user::shared_size(*inode.object));
            result.st_blocks = int64_t(user::shared_pages_backed(*inode.object) * (4096 / 512));
        }
    };
    fs.information = [](const Node&, tunix_fs_info& out) {
        out.block_bytes = out.fragment_bytes = 4096;
        out.blocks = memory::pages.managed_pages();
        out.blocks_free = out.blocks_available = memory::pages.free_pages();
        out.inodes = out.inodes_free = out.inodes_available = UINT64_MAX;
        out.name_max = TU_NAME_MAX;
        __builtin_memcpy(out.type, "scratch", sizeof("scratch"));
        return 0L;
    };
    return fs;
}();
}

long private_scratch(const security::Credentials& owner, Path& result) {
    auto* state = scratch::make<scratch::Backing>();
    if (!state)
        return -TU_ENOMEM;
    state->destroy = [](Mount* mount) { scratch::drop(static_cast<scratch::Backing*>(mount)); };
    state->drain = scratch::drain;
    state->device = new_filesystem_identity();
    if (!state->device) {
        release(state);
        return -TU_ENOSPC;
    }
    state->attached = false;
    state->read_only = false;
    state->filesystem = &scratch::filesystem;
    scratch::Inode* node;
    const auto error = scratch::inode(*state, TU_S_IFDIR | 0700, owner.user.effective,
                                      owner.group.effective, nullptr, node);
    if (error) {
        release(state);
        return error;
    }
    state->root = scratch::entry("", nullptr, *node);
    auto* root = state->root;
    release(node);
    release(state);
    if (!root)
        return -TU_ENOMEM;
    root->linked = true;
    root->node->links = 2;
    result = Path::adopt(root);
    return 0;
}
}
