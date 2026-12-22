// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pages.hpp"
#include <kernel/fsnotify.hpp>

namespace kernel::userfs {
namespace {
constexpr uint64_t second = 1000000000;

uint64_t expiry(uint64_t seconds, uint32_t ns) {
    auto now = clock::now();
    if (ns > UINT64_MAX - now || seconds > (UINT64_MAX - now - ns) / second)
        return UINT64_MAX;
    return now + seconds * second + ns;
}

bool valid(const fuse_attr& a) {
    auto type = a.mode & TU_S_IFMT;
    return (type == TU_S_IFREG || type == TU_S_IFDIR || type == TU_S_IFLNK) &&
           a.size <= INT64_MAX && a.blocks <= INT64_MAX && a.atimensec < second &&
           a.mtimensec < second && a.ctimensec < second;
}

void attributes(const vfs::Node& n, tunix_stat& result) {
    const auto& i = reinterpret_cast<const Inode&>(n);
    const auto& a = i.attributes;
    result.st_atim = {int64_t(a.atime), a.atimensec};
    result.st_mtim = {int64_t(a.mtime), a.mtimensec};
    result.st_ctim = {int64_t(a.ctime), a.ctimensec};
    // A subsequent stat must observe this machine's edits even if the
    // provider is still writing an earlier snapshot of the same page.
    if (auto* p = pages(i); p && dirty(*p)) {
        if (auto now = __atomic_load_n(&p->modified, __ATOMIC_ACQUIRE))
            result.st_ctim = result.st_mtim = {int64_t(now / second), int64_t(now % second)};
    }
    result.st_blocks = a.blocks;
    if (a.blksize)
        result.st_blksize = a.blksize;
}

void release_node(vfs::Node* n) {
    auto& v = volume(*n);
    auto& i = inode(*n);
    {
        LockedIrq guard(v.cache_lock);
        auto* item = v.inodes.find(n->inode);
        if (item == &i.index)
            v.inodes.remove(i.index);
    }
    release_pages(i);
    forget(v, n->inode, i.lookups);
    memory::deallocate(i.target);
    destroy(&i);
}

// Weak index links remain protected through the last decrement. Never
// resurrect a dying node whose final callback has yet to remove the link.
Inode* pin(Volume& v, uint64_t id) {
    auto* entry = v.inodes.find(id);
    if (!entry)
        return nullptr;
    auto* object = static_cast<Inode*>(entry->object);
    auto& count = object->node.references;
    unsigned refs = __atomic_load_n(&count, __ATOMIC_RELAXED);
    while (refs && refs < UINT32_MAX) {
        if (__atomic_compare_exchange_n(&count, &refs, refs + 1, false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return object;
    }
    if (!refs)
        v.inodes.remove(*entry);
    return nullptr;
}

long readlink(const vfs::Node& n, char* output, size_t capacity) {
    auto& i = reinterpret_cast<const Inode&>(n);
    if (!i.target)
        return -TU_EINVAL;
    if (n.bytes > capacity)
        return -TU_ENAMETOOLONG;
    __builtin_memcpy(output, i.target, n.bytes);
    return long(n.bytes);
}

// Lookup and READDIRPLUS each transfer one reference. Once adopted, the
// accumulated count follows the inode through aliases, open files and VMAs.
long acquire(Volume& v, const fuse_entry_out& entry, Inode*& result, uint64_t observed = 0) {
    const auto id = entry.nodeid;
    const auto& attr = entry.attr;
    if (!valid(attr) || entry.attr_valid_nsec >= second)
        return -TU_EIO;
    {
        LockedIrq guard(v.cache_lock);
        result = pin(v, id);
    }
    if (!result) {
        auto* candidate = create<Inode>();
        if (!candidate)
            return -TU_ENOMEM;
        auto& n = candidate->node;
        n.mount = &v.mount;
        vfs::retain(v.mount);
        n.inode = id;
        n.mode = attr.mode & TU_S_IFMT;
        n.operations = &operations;
        n.metadata_lock = &candidate->metadata;
        n.destroy = release_node;
        candidate->generation = entry.generation;
        if (n.mode == TU_S_IFLNK) {
            candidate->target = static_cast<char*>(memory::allocate(TU_PATH_MAX));
            if (!candidate->target) {
                vfs::release(&n);
                return -TU_ENOMEM;
            }
            auto size =
                request(v, FUSE_READLINK, id, {}, Response(candidate->target, TU_PATH_MAX - 1, 1));
            if (size < 0 || contains(candidate->target, size_t(size), 0)) {
                vfs::release(&n);
                return size < 0 ? size : -TU_EIO;
            }
            n.bytes = size_t(size);
        }
        update(*candidate, attr, entry.attr_valid, entry.attr_valid_nsec);
        {
            LockedIrq guard(v.cache_lock);
            result = pin(v, id);
            if (!result) {
                v.inodes.insert(candidate->index, id, candidate);
                result = candidate;
                candidate = nullptr;
            }
        }
        if (candidate)
            vfs::release(&candidate->node);
    }
    if (result->generation != entry.generation ||
        update(*result, attr, entry.attr_valid, entry.attr_valid_nsec, observed)) {
        vfs::release(&result->node);
        result = nullptr;
        return -TU_EIO;
    }
    if (id != FUSE_ROOT_ID)
        __atomic_add_fetch(&result->lookups, uint64_t(1), __ATOMIC_RELAXED);
    return 0;
}

Name* make_name(vfs::Dentry* parent, const char* name) {
    auto* result = create<Name>();
    if (!result)
        return nullptr;
    auto& e = result->entry;
    for (unsigned j = 0; (result->text[j] = name[j]); ++j) {
    }
    e.name = e.mutable_name = result->text;
    e.parent = parent ? parent : &e;
    if (parent)
        vfs::retain(*parent);
    e.destroy = [](vfs::Dentry* entry) {
        if (entry->node && entry->parent == entry) {
            LockedIrq guard(volume(*entry->node).cache_lock);
            inode(*entry->node).directory = nullptr;
        }
        destroy(reinterpret_cast<Name*>(entry));
    };
    return result;
}

// The index owns one pin per name. Release displaced entries only after
// cache_lock, since a last pin may retire pages or queue FORGET.
bool erase(Volume& v, Name& name, bool unlinked, bool idle_only = false) {
    if (!v.names.remove(name.entry, idle_only))
        return false;
    if (name.entry.node && vfs::directory(name.entry))
        inode(*name.entry.node).directory = nullptr;
    if (unlinked)
        __atomic_store_n(&name.entry.linked, false, __ATOMIC_RELEASE);
    vfs::unlink_name(v, name);
    --v.entry_count;
    return true;
}

void insert(Volume& v, Name& name) {
    v.names.insert(name.entry, false);
    if (name.entry.node && vfs::directory(name.entry))
        inode(*name.entry.node).directory = &name.entry;
    vfs::link_name(v, name);
    ++v.entry_count;
}

// Match the ordinary VFS metadata shrinker work quantum. The name index
// checks references under the same shard that pins hits for path walks.
void prune(void* context) {
    auto& v = *static_cast<Volume*>(context);
    v.buffers.reclaim();
    for (size_t scan = 0; scan < 64; ++scan) {
        Name* old;
        {
            LockedIrq guard(v.cache_lock);
            if (v.retired || scan >= v.entry_count)
                return;
            old = v.oldest_name;
            auto& e = old->entry;
            if (inode(*e.parent->node).editing ||
                (e.node && __atomic_load_n(&e.node->notify_mask, __ATOMIC_RELAXED)) ||
                !erase(v, *old, false, true)) {
                vfs::unlink_name(v, *old);
                vfs::link_name(v, *old);
                continue;
            }
        }
        vfs::release(&old->entry);
    }
}

long probe(const vfs::Path& path, const char* name, vfs::Path* output,
           const security::Credentials& credentials, uint64_t& epoch) {
    auto& v = volume(*path->node);
    if (!allowed(v, credentials))
        return -TU_EACCES;
    if (disconnected(v))
        return -TU_ENOTCONN;
    if (__atomic_load_n(&inode(*path->node).editing, __ATOMIC_ACQUIRE))
        return -TU_EAGAIN;
    if (!epoch)
        epoch = clock::now();
    if (!name)
        return __atomic_load_n(&inode(*path->node).until, __ATOMIC_ACQUIRE) >= epoch ? 0
                                                                                     : -TU_EAGAIN;
    auto& advice = inode(*path->node).advise_plus;
    if ((v.channel.negotiated & FUSE_READDIRPLUS_AUTO) &&
        !__atomic_load_n(&advice, __ATOMIC_RELAXED))
        __atomic_store_n(&advice, true, __ATOMIC_RELAXED);
    vfs::Path hit;
    if (auto error = v.names.lookup(*path, name, hit))
        return error;
    auto& record = reinterpret_cast<Name&>(*hit);
    if (__atomic_load_n(&record.until, __ATOMIC_ACQUIRE) < epoch)
        return -TU_EAGAIN;
    if (!hit->node)
        return -TU_ENOENT;
    *output = static_cast<vfs::Path&&>(hit);
    return 0;
}

long getattr(Inode& i, vfs::File* file, const security::Credentials* credentials, uint64_t revision,
             uint64_t observed) {
    auto& n = i.node;
    fuse_getattr_in in{};
    if (file && file->context && file->node == &n && !vfs::directory(n)) {
        in.getattr_flags = FUSE_GETATTR_FH;
        in.fh = handle(*file).id;
    }
    fuse_attr_out out{};
    auto size = request(volume(n), FUSE_GETATTR, n.inode, {Bytes(in)}, Response(out), credentials);
    if (size < 0)
        return size;
    if (revision != __atomic_load_n(&i.revision, __ATOMIC_ACQUIRE))
        return 0;
    return update(i, out.attr, out.attr_valid, out.attr_valid_nsec, observed);
}

long fetch(const vfs::Path& path, const char* name, const security::Credentials& credentials,
           vfs::File* file) {
    auto& n = *path->node;
    auto& v = volume(n);
    auto& i = inode(n);
    if (serving(v))
        return -TU_EDEADLK;
    const auto observed = clock::now();
    auto revision = __atomic_load_n(&i.revision, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&i.editing, __ATOMIC_ACQUIRE)) {
        auto idle = [](void* p) {
            return !__atomic_load_n(&static_cast<Inode*>(p)->editing, __ATOMIC_ACQUIRE);
        };
        auto result = wait_event(i.edited, idle, &i);
        return result == thread::WaitResult::ready ? 0 : -TU_EINTR;
    }
    if (!name)
        return getattr(i, file, &credentials, revision, observed);
    fuse_entry_out out{};
    auto size = request(v, FUSE_LOOKUP, n.inode, {string(name)}, Response(out), &credentials);
    if (size < 0 && size != -TU_ENOENT)
        return size;
    return cache_entry(path, name, out, revision, nullptr, observed);
}

long admit(const vfs::Path& root, const vfs::Path& covered) {
    auto& v = volume(*root->node);
    tunix_stat st;
    vfs::stat(*covered, st);
    if (v.uid && (st.st_uid != v.uid || (st.st_mode & 0022)))
        return -TU_EACCES;
    if ((st.st_mode & 0300) != 0300 && v.uid)
        return -TU_EACCES;
    return 0;
}

bool authorize(const vfs::Node& n, const security::Credentials& c, unsigned access) {
    if (!allowed(volume(n), c))
        return false;
    tunix_stat st;
    vfs::stat(n, st);
    return c.allows(st.st_mode, st.st_uid, st.st_gid, access);
}

const vfs::Deferred deferred{probe, fetch, enumerate, admit, change};
const vfs::Mutations mutations{nullptr, nullptr, nullptr, nullptr, userfs::attributes};
}

const vfs::Filesystem filesystem{
    .name = "fuse",
    .lookup = [](vfs::Dentry&, const char*, vfs::Path&) -> long { return -TU_EACCES; },
    .entry = nullptr,
    .mountable = true,
    .authorize = authorize,
    .metadata = attributes,
    .readlink = readlink,
    .mutations = &mutations,
    .information = information,
    .sync_backing = synchronize,
    .entry_identity = true,
    .xattr = xattr,
    .deferred = &deferred};

bool allowed(const Volume& v, const security::Credentials& c) {
    auto matches = [](const security::Ids& ids, uint32_t owner) {
        return ids.real == owner && ids.effective == owner && ids.saved == owner;
    };
    return (v.options.flags & TU_UF_ALLOW_OTHER) ||
           (matches(c.user, v.uid) && matches(c.group, v.gid));
}

long refresh_data(vfs::File& file) {
    auto& i = inode(*file.node);
    if (!(volume(i.node).channel.negotiated & FUSE_AUTO_INVAL_DATA))
        return 0;
    const auto now = clock::now();
    if (__atomic_load_n(&i.until, __ATOMIC_ACQUIRE) >= now || dirty(*pages(i)))
        return 0;
    return getattr(i, &file, nullptr, __atomic_load_n(&i.revision, __ATOMIC_ACQUIRE), now);
}

void uncertain(Inode& i) {
    Guard guard(i.metadata);
    expire(i);
    if (auto* p = pages(i); p && !dirty(*p))
        invalidate(i, 0, UINT64_MAX / page + 1);
}

long update(Inode& i, const fuse_attr& a, uint64_t seconds, uint32_t ns, uint64_t observed) {
    auto& n = i.node;
    if (!valid(a) || ns >= second || (a.mode & TU_S_IFMT) != (n.mode & TU_S_IFMT))
        return -TU_EIO;
    Guard guard(i.metadata);
    // Replies can arrive out of order. Fence older observations as well as
    // local changes. expire() can run independently of the metadata lock.
    auto previous = __atomic_load_n(&i.changed, __ATOMIC_ACQUIRE);
    if (observed && observed <= previous)
        return 0;
    const auto stamp = observed ? observed : clock::now();
    if (!__atomic_compare_exchange_n(&i.changed, &previous, stamp, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE) &&
        observed)
        return 0;
    // A provider can report the old EOF until our delayed WRITE completes.
    // Its metadata is still useful, but must never replace local dirty bytes.
    const bool local = pages(i) && dirty(*pages(i));
    // In writeback mode mtime often changes because the provider just
    // accepted our own snapshot. Preserve those clean frames. Providers
    // with out-of-band writers must invalidate affected ranges explicitly.
    const bool time_changed =
        a.mtime != i.attributes.mtime || a.mtimensec != i.attributes.mtimensec;
    if (!local && n.file_source && (a.size != n.bytes || (time_changed && !writeback(volume(n))))) {
        if (auto error = invalidate(i, 0, UINT64_MAX / page + 1, a.size))
            return error;
    }
    i.attributes = a;
    n.mode = a.mode & (TU_S_IFMT | 01777);
    n.uid = a.uid;
    n.gid = a.gid;
    n.links = a.nlink;
    if (!local && (n.mode & TU_S_IFMT) != TU_S_IFLNK)
        n.bytes = a.size;
    __atomic_store_n(&i.until, expiry(seconds, ns), __ATOMIC_RELEASE);
    if (__atomic_load_n(&i.changed, __ATOMIC_ACQUIRE) != stamp)
        __atomic_store_n(&i.until, uint64_t(0), __ATOMIC_RELEASE);
    return 0;
}

void expire(Inode& i) {
    __atomic_store_n(&i.changed, clock::now(), __ATOMIC_RELEASE);
    __atomic_store_n(&i.until, uint64_t(0), __ATOMIC_RELEASE);
}

long make_root(Volume& v, vfs::Path& output) {
    auto* entry = make_name(nullptr, "");
    if (!entry)
        return -TU_ENOMEM;
    fuse_entry_out stub{};
    stub.nodeid = FUSE_ROOT_ID;
    stub.attr.mode = TU_S_IFDIR | 0700;
    stub.attr.uid = v.uid;
    stub.attr.gid = v.gid;
    Inode* root;
    if (auto error = acquire(v, stub, root)) {
        vfs::release(&entry->entry);
        return error;
    }
    expire(*root);
    entry->entry.node = &root->node;
    v.mount.root = root->directory = &entry->entry;
    vfs::register_metadata(v.shrinker, &v, prune);
    output = vfs::Path::adopt(&entry->entry);
    return 0;
}

long cache_entry(const vfs::Path& path, const char* name, const fuse_entry_out& details,
                 uint64_t revision, vfs::Path* output, uint64_t observed) {
    auto& v = volume(*path->node);
    if (details.nodeid == FUSE_ROOT_ID || details.entry_valid_nsec >= second) {
        if (details.nodeid > FUSE_ROOT_ID)
            forget(v, details.nodeid, 1);
        return -TU_EIO;
    }
    auto* candidate = make_name(path.get(), name);
    if (!candidate) {
        prune(&v);
        candidate = make_name(path.get(), name);
    }
    if (!candidate) {
        if (details.nodeid)
            forget(v, details.nodeid, 1);
        return -TU_ENOMEM;
    }
    if (details.nodeid) {
        Inode* node;
        if (auto error = acquire(v, details, node, observed)) {
            vfs::release(&candidate->entry);
            forget(v, details.nodeid, 1);
            return error;
        }
        candidate->entry.node = &node->node;
    }
    candidate->until = expiry(details.entry_valid, details.entry_valid_nsec);
    vfs::Dentry* displaced = nullptr;
    long error = 0;
    {
        LockedIrq guard(v.cache_lock);
        if (v.retired) {
            error = -TU_ENOTCONN;
        } else if (!revision ||
                   (revision == inode(*path->node).revision && !inode(*path->node).editing)) {
            auto* old = v.names.find(*path, name);
            auto* node = candidate->entry.node;
            if (node && vfs::directory(*node) && inode(*node).directory &&
                inode(*node).directory != old) {
                // An inode cannot have multiple directory parents.
                error = -TU_EIO;
            } else if (old && old->node == node) {
                __atomic_store_n(&reinterpret_cast<Name*>(old)->until, candidate->until,
                                 __ATOMIC_RELEASE);
            } else {
                if (old) {
                    erase(v, *reinterpret_cast<Name*>(old), true);
                    displaced = old;
                }
                insert(v, *candidate);
                old = &candidate->entry;
                candidate = nullptr;
            }
            if (!error && output && old->node)
                *output = path.within(old);
        }
    }
    if (candidate)
        vfs::release(&candidate->entry);
    vfs::release(displaced);
    return error;
}

void remove_name(const vfs::Path& path, const char* name, const vfs::Path* replacement) {
    auto& v = volume(*path->node);
    vfs::Dentry *old = nullptr, *parent = nullptr;
    {
        LockedIrq guard(v.cache_lock);
        if (v.retired)
            return;
        old = v.names.find(*path, name);
        if (old)
            erase(v, *reinterpret_cast<Name*>(old), true);
        if (replacement) {
            // Preserve cwd, open descriptions, marks and descendants across
            // rename. The source entry keeps its cache pin throughout.
            auto& moved = *reinterpret_cast<Name*>(replacement->get());
            erase(v, moved, false);
            parent = moved.entry.parent;
            vfs::retain(*path);
            vfs::fsnotify::move_name(moved.entry, *path, name);
            insert(v, moved);
        }
    }
    vfs::release(parent);
    vfs::release(old);
}

void retire_cache(Volume& v) {
    vfs::unregister_metadata(v.shrinker);
    {
        LockedIrq guard(v.cache_lock);
        if (v.retired)
            return;
        v.retired = true;
        v.names.close();
    }
    for (;;) {
        Name* old;
        {
            LockedIrq guard(v.cache_lock);
            if (!(old = v.oldest_name))
                break;
            erase(v, *old, false);
        }
        vfs::release(&old->entry);
    }
}

// Entry notifications do not call back into the provider. Invalidate even
// negative hits and suppress older LOOKUP and READDIRPLUS replies. DELETE
// identifies a particular child, so a late message cannot unlink its successor.
static long notify_entry(Volume& v, int code, const void* data, size_t length) {
    const bool deleted = code == FUSE_NOTIFY_DELETE;
    size_t fixed = deleted ? sizeof(fuse_notify_delete_out) : sizeof(fuse_notify_inval_entry_out);
    if (length <= fixed)
        return -TU_EINVAL;
    uint64_t parent, child = 0;
    unsigned size;
    if (deleted) {
        const auto& msg = *static_cast<const fuse_notify_delete_out*>(data);
        parent = msg.parent;
        child = msg.child;
        size = msg.namelen;
        if (!child)
            return -TU_EINVAL;
    } else {
        const auto& msg = *static_cast<const fuse_notify_inval_entry_out*>(data);
        parent = msg.parent;
        size = msg.namelen;
        if (msg.flags & ~FUSE_EXPIRE_ONLY)
            return -TU_EINVAL;
    }
    const char* name = static_cast<const char*>(data) + fixed;
    if (!size || size > TU_NAME_MAX || length != fixed + size + 1 || name[size] ||
        contains(name, size, 0) || contains(name, size, '/') ||
        (name[0] == '.' && (size == 1 || (size == 2 && name[1] == '.'))))
        return -TU_EINVAL;
    Inode* dir;
    vfs::Dentry* removed = nullptr;
    long result = 0;
    {
        LockedIrq guard(v.cache_lock);
        if (v.retired || !(dir = pin(v, parent)))
            return -TU_ENOENT;
        __atomic_add_fetch(&dir->revision, uint64_t(1), __ATOMIC_RELEASE);
        expire(*dir);
        auto* d = dir->directory ? v.names.find(*dir->directory, name) : nullptr;
        if (!d || (child && (!d->node || d->node->inode != child))) {
            result = -TU_ENOENT;
        } else {
            auto& hit = *reinterpret_cast<Name*>(d);
            __atomic_store_n(&hit.until, uint64_t(0), __ATOMIC_RELEASE);
            if (d->node)
                expire(inode(*d->node));
            if (deleted && !dir->editing) {
                erase(v, hit, true);
                removed = d;
            }
        }
    }
    if (removed) {
        vfs::fsnotify::child(dir->node, name,
                             TU_IN_DELETE | (vfs::directory(*removed) ? TU_IN_ISDIR : 0));
        vfs::fsnotify::inode(*removed->node, TU_IN_DELETE_SELF);
        vfs::release(removed);
    }
    vfs::release(&dir->node);
    return result;
}

long notification(Volume& v, int code, const void* data, size_t length) {
    if (code == FUSE_NOTIFY_INVAL_ENTRY || code == FUSE_NOTIFY_DELETE)
        return notify_entry(v, code, data, length);
    if (code != FUSE_NOTIFY_INVAL_INODE)
        return -TU_ENOSYS;
    if (length != sizeof(fuse_notify_inval_inode_out))
        return -TU_EINVAL;
    auto& msg = *static_cast<const fuse_notify_inval_inode_out*>(data);
    Inode* node;
    {
        LockedIrq guard(v.cache_lock);
        node = pin(v, msg.ino);
        if (!node)
            return -TU_ENOENT;
        __atomic_add_fetch(&node->revision, uint64_t(1), __ATOMIC_RELEASE);
    }
    expire(*node);
    long result = 0;
    if (msg.off >= 0) {
        uint64_t first = uint64_t(msg.off) / page;
        auto end = msg.len <= 0 ? UINT64_MAX / page + 1
                                : (uint64_t(msg.off) + uint64_t(msg.len) - 1) / page + 1;
        result = invalidate(*node, first, end - first);
    }
    vfs::release(&node->node);
    return result;
}
}
