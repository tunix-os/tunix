// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fsnotify.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/object_index.hpp>
#include <new>

namespace kernel::vfs {
struct Directory {
    thread::Mutex lock;
    ObjectIndex names, cookies;
    uint64_t revision = 1, next_cookie = 2;
};

namespace {
Mount* published_mounts;
uint64_t mount_count, inode_count, dentry_count;

struct Lock {
    thread::Mutex* mutex;

    explicit Lock(thread::Mutex* value) : mutex(value) {
        if (mutex && !mutex->lock())
            debug::panic("namespace", "invalid mutation context");
    }

    ~Lock() {
        if (mutex)
            mutex->unlock();
    }
};

struct Inode {
    Node node{};
    thread::Mutex metadata;
    Directory directory;
};

struct Entry {
    Dentry entry{};
    ObjectNode name_index, cookie_index;
    char name[TU_NAME_MAX + 1]{};
};

template <class T> T* allocate() {
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T{} : nullptr;
}

long valid_name(const char* name) {
    if (!name || !*name)
        return -TU_EINVAL;
    if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])))
        return -TU_EINVAL;
    unsigned n = 0;
    while (name[n]) {
        if (n == TU_NAME_MAX)
            return -TU_ENAMETOOLONG;
        if (name[n++] == '/')
            return -TU_EINVAL;
    }
    return 0;
}

unsigned __int128 name_key(const char* name) {
    uint64_t value = UINT64_C(14695981039346656037);
    while (*name)
        value = (value ^ uint8_t(*name++)) * UINT64_C(1099511628211);
    return static_cast<unsigned __int128>(value) << 64;
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void copy(char* out, const char* name) {
    do {
        *out++ = *name;
    } while (*name++);
}

Dentry* find(Directory& directory, const char* name) {
    const auto key = name_key(name);
    // Cookies are unique within a directory. Full names disambiguate equal
    // hashes without a separate node allocation or a fixed bucket array.
    for (auto* node = directory.names.lower_bound(key); node && (node->key >> 64) == (key >> 64);
         node = directory.names.lower_bound(node->key + 1)) {
        auto* entry = static_cast<Dentry*>(node->object);
        if (equal(entry->name, name))
            return entry;
    }
    return nullptr;
}

bool room(const Directory& directory) {
    return directory.revision != UINT64_MAX && directory.next_cookie < uint64_t(INT64_MAX);
}

void insert(Directory& directory, Dentry& entry) {
    static_assert(offsetof(Entry, entry) == 0);
    auto& value = reinterpret_cast<Entry&>(entry);
    entry.cookie = directory.next_cookie++;
    if (!directory.names.insert(value.name_index, name_key(entry.name) | entry.cookie, &entry) ||
        !directory.cookies.insert(value.cookie_index, entry.cookie, &entry))
        debug::panic("namespace", "duplicate managed directory index");
    __atomic_store_n(&entry.linked, true, __ATOMIC_RELEASE);
    ++directory.revision;
}

void remove(Directory& directory, Dentry& entry) {
    auto& value = reinterpret_cast<Entry&>(entry);
    if (!directory.names.remove(value.name_index) || !directory.cookies.remove(value.cookie_index))
        debug::panic("namespace", "missing managed directory index");
    __atomic_store_n(&entry.linked, false, __ATOMIC_RELEASE);
    ++directory.revision;
}

void links(Node& node, int delta, bool clear = false) {
    Lock guard(node.metadata_lock);
    if (clear)
        node.links = 0;
    else if (delta < 0)
        node.links -= unsigned(-delta);
    else
        node.links += unsigned(delta);
}

long lookup(Dentry& directory, const char* name, Path& result) {
    auto* children = directory.node->children;
    if (!children)
        return -TU_ENOTDIR;
    Lock lock(&children->lock);
    if (!__atomic_load_n(&directory.linked, __ATOMIC_ACQUIRE))
        return -TU_ENOENT;
    auto* child = find(*children, name);
    if (!child)
        return -TU_ENOENT;
    result = Path(child);
    return 0;
}

long enumerate(File& file, int64_t cookie, tunix_dirent& result) {
    auto& directory = *file.entry;
    auto* children = directory.node->children;
    if (!children || cookie < 0)
        return -TU_EINVAL;
    Lock lock(&children->lock);
    Dentry* child = nullptr;
    const char* name = nullptr;
    if (cookie < 2) {
        const auto& mount = *directory.node->mount;
        child = cookie ? (mount.root == &directory && mount.covered && mount.attached
                              ? mount.covered->parent
                              : directory.parent)
                       : &directory;
        name = cookie ? ".." : ".";
    } else {
        const auto* node = children->cookies.lower_bound(uint64_t(cookie));
        if (!node)
            return 0;
        child = static_cast<Dentry*>(node->object);
        name = child->name;
    }
    result = {};
    result.d_ino = child->node->inode;
    result.d_type = (child->node->mode & TU_S_IFMT) >> 12;
    result.d_reclen = sizeof(result);
    result.d_off = cookie < 2 ? cookie + 1 : int64_t(child->cookie + 1);
    copy(result.d_name, name);
    return 1;
}

const Filesystem filesystem{"managed-namespace", lookup, enumerate, true, true};
const Operations directory_operations{};

Entry* make_entry(const char* name, Dentry* parent, Node& node) {
    auto* value = allocate<Entry>();
    if (!value)
        return nullptr;
    __atomic_add_fetch(&dentry_count, uint64_t(1), __ATOMIC_RELAXED);
    copy(value->name, name);
    value->entry.name = value->entry.mutable_name = value->name;
    value->entry.parent = parent ? parent : &value->entry;
    if (parent)
        retain(*parent);
    value->entry.node = &node;
    retain(node);
    value->entry.linked = false;
    value->entry.destroy = [](Dentry* entry) {
        auto* value = reinterpret_cast<Entry*>(entry);
        __atomic_sub_fetch(&dentry_count, uint64_t(1), __ATOMIC_RELAXED);
        value->~Entry();
        memory::deallocate(value);
    };
    return value;
}
}

long append_legacy_mounts_locked(BootMount* output, unsigned capacity, unsigned& count) {
    for (auto* mount = published_mounts; mount; mount = mount->legacy_next) {
        if (!output) {
            if (count == UINT32_MAX)
                return -TU_EOVERFLOW;
            ++count; // Upper bound, including aliases filtered by the capture.
            continue;
        }
        bool duplicate = false;
        for (unsigned i = 0; i < count; ++i)
            duplicate |= output[i].root.get() == mount->root;
        if (duplicate)
            continue;
        if (count == capacity)
            return -TU_EAGAIN;
        output[count].root = Path(mount->root);
        output[count++].covered = Path(mount->covered);
    }
    return 0;
}

MountBinding::~MountBinding() {
    detach();
}

long MountBinding::attach(const Path& covered, const Path& root) {
    if (covered.view() || root.view())
        return -TU_ENOTSUP; // Scoped publication requires the namespace topology owner.
    if (!covered || !root || !directory(*covered) || !directory(*root))
        return -TU_ENOTDIR;
    NamespaceWrite topology;
    auto& mount = *root->node->mount;
    if (root_ || covered->mounted || mount.covered || mount.attached || mount.root != root.get() ||
        covered->node->mount == &mount || covered->node->mount->root == covered.get() ||
        !mount.filesystem->mountable || !covered->node->mount->filesystem->mountpoints ||
        !__atomic_load_n(&covered->linked, __ATOMIC_ACQUIRE))
        return -TU_EBUSY;
    for (auto* ancestor = covered->node->mount;;) {
        if (ancestor == &mount)
            return -TU_EINVAL;
        // Detach stops pathname traversal, but preserves this owning edge.
        // Follow it too: an otherwise acyclic publication could leak both
        // namespaces by closing a cycle through a detached mount's cover.
        if (!ancestor->covered)
            break;
        ancestor = ancestor->covered->node->mount;
    }
    root_ = root; // Own the root before exposing the borrowed topology edge.
    retain(*covered);
    mount.covered = covered.get();
    mount.attached = true;
    covered->mounted = &mount;
    mount.legacy_next = published_mounts;
    published_mounts = &mount;
    block::observation::mounted(mount.storage_observation, true);
    return 0;
}

void MountBinding::detach() {
    (void)detach_if(nullptr, nullptr);
}

long MountBinding::detach_if(long (*prepare)(void*, unsigned), void* context) {
    Path retired;
    fsnotify::Mark* marks = nullptr;
    {
        NamespaceWrite topology;
        if (prepare)
            if (auto error = prepare(context, root_ ? 1 : 0))
                return error;
        if (!root_)
            return 0;
        auto& mount = *root_->node->mount;
        if (!mount.covered || mount.covered->mounted != &mount)
            debug::panic("namespace", "mount publication ownership lost");
        auto** link = &published_mounts;
        while (*link && *link != &mount)
            link = &(*link)->legacy_next;
        if (!*link)
            debug::panic("namespace", "legacy registry lost publication");
        *link = mount.legacy_next;
        mount.legacy_next = nullptr;
        mount.covered->mounted = nullptr;
        mount.attached = false;
        block::observation::mounted(mount.storage_observation, false);
        if (!mount.published_views)
            fsnotify::begin_unmount(mount, marks);
        retired.swap(root_);
    }
    fsnotify::finish_unmount(*retired->node->mount, marks);
    return 0;
}

static Node* make_inode(Mount& mount, uint64_t inode, uint32_t mode, const Operations* operations,
                        const uint8_t* data, size_t bytes) {
    if (mount.filesystem != &filesystem || !inode || bytes > INT64_MAX ||
        ((mode & TU_S_IFMT) != TU_S_IFREG && (mode & TU_S_IFMT) != TU_S_IFDIR))
        return nullptr;
    auto* result = allocate<Inode>();
    if (!result)
        return nullptr;
    result->node = {&mount,
                    inode,
                    mode,
                    0,
                    data,
                    bytes,
                    (mode & TU_S_IFMT) == TU_S_IFDIR ? &directory_operations : operations};
    if (!result->node.operations) {
        memory::deallocate(result);
        return nullptr;
    }
    __atomic_add_fetch(&inode_count, uint64_t(1), __ATOMIC_RELAXED);
    retain(*result->node.mount);
    result->node.metadata_lock = &result->metadata;
    result->node.children = directory(result->node) ? &result->directory : nullptr;
    result->node.destroy = [](Node* node) {
        auto* value = reinterpret_cast<Inode*>(node);
        if (value->directory.cookies.count())
            debug::panic("namespace", "destroying nonempty directory");
        __atomic_sub_fetch(&inode_count, uint64_t(1), __ATOMIC_RELAXED);
        value->~Inode();
        memory::deallocate(value);
    };
    return &result->node;
}

Node* namespace_inode(const Path& root, uint64_t inode, uint32_t mode, const Operations* operations,
                      const uint8_t* data, size_t bytes) {
    return root ? make_inode(*root->node->mount, inode, mode, operations, data, bytes) : nullptr;
}

Path namespace_root(uint64_t device) {
    auto* mount = allocate<Mount>();
    if (!mount)
        return {};
    __atomic_add_fetch(&mount_count, uint64_t(1), __ATOMIC_RELAXED);
    mount->device = device;
    mount->attached = false;
    mount->filesystem = &filesystem;
    mount->destroy = [](Mount* mount) {
        __atomic_sub_fetch(&mount_count, uint64_t(1), __ATOMIC_RELAXED);
        memory::deallocate(mount);
    };
    auto* node = make_inode(*mount, 1, TU_S_IFDIR | 0755, &directory_operations, nullptr, 0);
    if (!node) {
        release(mount);
        return {};
    }
    auto* root = make_entry("", nullptr, *node);
    release(node);
    release(mount);
    if (!root)
        return {};
    root->entry.linked = true;
    root->entry.node->links = 2;
    root->entry.node->mount->root = &root->entry;
    return Path::adopt(&root->entry);
}

long namespace_link(const Path& parent, const char* name, Node& node, Path* result,
                    uint64_t expected_revision) {
    const auto error = valid_name(name);
    if (error)
        return error;
    if (!parent || !parent->node->children || (result && *result))
        return -TU_EINVAL;
    if (node.mount != parent->node->mount)
        return -TU_EXDEV;
    if (!node.metadata_lock)
        return -TU_EROFS;
    if ((node.mode & TU_S_IFMT) != TU_S_IFREG && (node.mode & TU_S_IFMT) != TU_S_IFDIR &&
        (node.mode & TU_S_IFMT) != TU_S_IFCHR)
        return -TU_ENOTSUP;
    auto* entry = make_entry(name, parent.get(), node);
    if (!entry)
        return -TU_ENOMEM;
    Path prepared = Path::adopt(&entry->entry);
    {
        NamespaceRead topology;
        auto& children = *parent->node->children;
        Lock lock(&children.lock);
        Lock metadata(node.metadata_lock);
        if (!__atomic_load_n(&parent->linked, __ATOMIC_ACQUIRE))
            return -TU_ENOENT;
        if (expected_revision && children.revision != expected_revision)
            return -TU_EAGAIN;
        if (find(children, name))
            return -TU_EEXIST;
        if (!room(children) || node.links == UINT64_MAX)
            return -TU_ENOSPC;
        if (directory(node) && node.links)
            return -TU_EPERM; // No directory hard links/cycles.
        if (directory(node))
            links(*parent->node, 1);
        node.links += directory(node) ? 2 : 1;
        retain(entry->entry); // Directory membership owns the publication.
        insert(children, entry->entry);
        if (!directory(node) && node.links > 1)
            fsnotify::inode(node, TU_IN_ATTRIB);
        fsnotify::child(*parent->node, name, TU_IN_CREATE | (directory(node) ? TU_IN_ISDIR : 0));
        if (result)
            *result = prepared;
    }
    return 0;
}

long namespace_unlink(const Path& parent, const char* name, bool remove_directory) {
    const auto error = valid_name(name);
    if (error)
        return error;
    if (!parent || !parent->node->children)
        return -TU_ENOTDIR;
    Path removed;
    {
        NamespaceRead topology;
        auto& children = *parent->node->children;
        Lock lock(&children.lock);
        if (!__atomic_load_n(&parent->linked, __ATOMIC_ACQUIRE))
            return -TU_ENOENT;
        auto* entry = find(children, name);
        if (!entry)
            return -TU_ENOENT;
        if (mountpoint(*entry))
            return -TU_EBUSY;
        if (directory(*entry) != remove_directory)
            return remove_directory ? -TU_ENOTDIR : -TU_EISDIR;
        Lock child(remove_directory ? &entry->node->children->lock : nullptr);
        if (remove_directory && entry->node->children->cookies.count())
            return -TU_ENOTEMPTY;
        if (children.revision == UINT64_MAX)
            return -TU_EOVERFLOW;
        remove(children, *entry);
        links(*entry->node, -1, remove_directory);
        if (remove_directory)
            links(*parent->node, -1);
        removed = Path::adopt(entry); // Release membership only after every lock unwinds.
        if (!remove_directory)
            fsnotify::inode(*entry->node, TU_IN_ATTRIB);
        fsnotify::child(*parent->node, name, TU_IN_DELETE | (remove_directory ? TU_IN_ISDIR : 0));
    }
    return 0;
}

long namespace_rename(const Path& source, const char* old_name, const Path& destination,
                      const char* new_name) {
    auto error = valid_name(old_name);
    if (!error)
        error = valid_name(new_name);
    if (error)
        return error;
    if (!source || !destination || !source->node->children || !destination->node->children)
        return -TU_ENOTDIR;
    if (source->node->mount != destination->node->mount)
        return -TU_EXDEV;
    Path replaced, old_parent;
    {
        NamespaceWrite topology(nullptr, source, destination);
        auto& from = *source->node->children;
        auto& to = *destination->node->children;
        // Rename owns the topology writer; no other directory mutation can
        // acquire its read lease. There is no lock-order inversion across dirs.
        Lock first(&from.lock);
        Lock second(&from == &to ? nullptr : &to.lock);
        if (!__atomic_load_n(&source->linked, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&destination->linked, __ATOMIC_ACQUIRE))
            return -TU_ENOENT;
        auto* entry = find(from, old_name);
        auto* target = find(to, new_name);
        if (!entry)
            return -TU_ENOENT;
        if (mountpoint(*entry) || (target && mountpoint(*target)))
            return -TU_EBUSY;
        if (entry == target || (target && entry->node == target->node))
            return 0;
        if (from.revision > UINT64_MAX - 3 || to.revision > UINT64_MAX - 3 ||
            to.next_cookie == uint64_t(INT64_MAX))
            return -TU_ENOSPC;
        if (target && directory(*entry) != directory(*target))
            return directory(*entry) ? -TU_ENOTDIR : -TU_EISDIR;
        if (target && target->node->children && target->node->children->cookies.count())
            return -TU_ENOTEMPTY;
        if (directory(*entry)) {
            for (auto* p = destination.get();;) {
                if (p == entry)
                    return -TU_EINVAL;
                if (p->parent == p)
                    break;
                p = p->parent;
            }
        }
        if (target) {
            remove(to, *target);
            links(*target->node, -1, directory(*target));
            if (directory(*target))
                links(*destination->node, -1);
            replaced = Path::adopt(target);
        }
        remove(from, *entry);
        if (source.get() != destination.get()) {
            retain(*destination);
            old_parent = Path::adopt(entry->parent);
            if (directory(*entry)) {
                links(*source->node, -1);
                links(*destination->node, 1);
            }
        }
        fsnotify::move_name(*entry, *destination, new_name);
        insert(to, *entry);
        fsnotify::moved(*source->node, old_name, *destination->node, *entry, target);
    }
    return 0;
}

uint64_t namespace_revision(const Path& directory) {
    if (!directory || !directory->node->children)
        return 0;
    NamespaceRead topology;
    Lock guard(&directory->node->children->lock);
    return __atomic_load_n(&directory->linked, __ATOMIC_ACQUIRE)
               ? directory->node->children->revision
               : 0;
}

bool namespace_current(const Path& directory, uint64_t revision) {
    return revision && namespace_revision(directory) == revision;
}

NamespaceStatistics namespace_statistics() {
    return {__atomic_load_n(&mount_count, __ATOMIC_RELAXED),
            __atomic_load_n(&inode_count, __ATOMIC_RELAXED),
            __atomic_load_n(&dentry_count, __ATOMIC_RELAXED)};
}

}
