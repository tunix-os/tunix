#include <kernel/ext2_vfs.hpp>
#include <kernel/ext2.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::ext2 {
namespace {
struct CachedInode {
    vfs::Node node{};
    Inode disk;
    CachedInode* next = nullptr;
};

struct Dentry {
    vfs::Dentry entry{};
    char name[256]{};
};
}

struct State {
    // Final mount retirement owns both geometry and the stable media lease.
    vfs::Mount mount{};
    partition::ReadOnlyView view;
    Workspace workspace;
    Volume volume;
    thread::Mutex mutex;
    CachedInode* buckets[64]{};
    unsigned count = 0;
    bool closing = false;
};

namespace {
uint64_t next_device = 0x20000;

struct Lock {
    thread::Mutex& mutex;

    Lock(thread::Mutex& m) : mutex(m) {
        if (!m.lock())
            debug::panic("ext2", "invalid inode context");
    }

    ~Lock() {
        mutex.unlock();
    }
};

template <class T> T* allocate() {
    auto* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

const Inode& inode(const vfs::Node& node) {
    return reinterpret_cast<const CachedInode*>(&node)->disk;
}

State& state(const vfs::Node& node) {
    return *reinterpret_cast<State*>(node.mount);
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t offset;
    if (!vfs::position_begin(file, offset))
        return -TU_EINTR;
    const auto& disk = inode(*file.node);
    const auto available = uint64_t(offset) < disk.size ? disk.size - uint64_t(offset) : 0;
    const auto total = bytes < available ? bytes : available;
    size_t done = 0;
    long error = 0;
    uint8_t buffer[4096];
    while (done < total) {
        const auto amount = total - done < sizeof(buffer) ? total - done : sizeof(buffer);
        error = state(*file.node).volume.read(disk, uint64_t(offset) + done, buffer, amount);
        if (error)
            break;
        if (!transfer.out(transfer.context, done, buffer, amount)) {
            error = -TU_EFAULT;
            break;
        }
        done += amount;
    }
    vfs::position_end(file, offset + int64_t(done));
    return done ? long(done) : error;
}

const vfs::Operations regular{read, nullptr, nullptr, nullptr};
const vfs::Operations directory{};

long intern(State& s, const Inode& disk, vfs::Node*& output) {
    // Cache ownership is separate from each returned pin. Allocate outside the
    // index mutex and recheck publication; reset retires those pins after unlock.
    const auto bucket = disk.number % 64;
    auto find = [&]() {
        for (auto* p = s.buckets[bucket]; p; p = p->next)
            if (p->disk.number == disk.number) {
                vfs::retain(p->node);
                output = &p->node;
                return true;
            }
        return false;
    };
    {
        Lock lock(s.mutex);
        if (s.closing)
            return -TU_ENOENT;
        if (find())
            return 0;
    }
    auto* prepared = allocate<CachedInode>();
    if (!prepared)
        return -TU_ENOMEM;
    prepared->disk = disk;
    prepared->node = {&s.mount,
                      disk.number,
                      disk.mode,
                      0,
                      nullptr,
                      size_t(disk.size),
                      (disk.mode & TU_S_IFMT) == TU_S_IFREG ? &regular : &directory};
    prepared->node.uid = disk.uid;
    prepared->node.gid = disk.gid;
    prepared->node.destroy = [](vfs::Node* p) {
        auto* object = reinterpret_cast<CachedInode*>(p);
        object->~CachedInode();
        memory::deallocate(object);
    };
    long error = 0;
    bool published = false;
    {
        Lock lock(s.mutex);
        if (s.closing)
            error = -TU_ENOENT;
        else if (!find()) {
            if (s.count == 1024)
                error = -TU_ENOSPC;
            else {
                vfs::retain(s.mount);
                prepared->next = s.buckets[bucket];
                s.buckets[bucket] = prepared;
                ++s.count;
                vfs::retain(prepared->node);
                output = &prepared->node;
                published = true;
            }
        }
    }
    if (!published) {
        prepared->~CachedInode();
        memory::deallocate(prepared);
    }
    return error;
}

long make_path(State& s, const Inode& disk, const char* name, vfs::Dentry* parent, vfs::Path& out) {
    auto* d = allocate<Dentry>();
    if (!d)
        return -TU_ENOMEM;
    vfs::Node* node;
    if (auto error = intern(s, disk, node)) {
        d->~Dentry();
        memory::deallocate(d);
        return error;
    }
    for (unsigned i = 0; (d->name[i] = name[i]); ++i) {
    }
    d->entry.name = d->name;
    d->entry.node = node;
    d->entry.parent = parent ? parent : &d->entry;
    if (parent)
        vfs::retain(*parent);
    d->entry.destroy = [](vfs::Dentry* p) {
        auto* object = reinterpret_cast<Dentry*>(p);
        object->~Dentry();
        memory::deallocate(object);
    };
    out = vfs::Path::adopt(&d->entry);
    return 0;
}

long lookup(vfs::Dentry& parent, const char* name, vfs::Path& out) {
    auto& s = state(*parent.node);
    Inode disk;
    if (auto error = s.volume.lookup(inode(*parent.node), name, disk))
        return error;
    if ((disk.mode & TU_S_IFMT) == TU_S_IFDIR) {
        for (auto* p = &parent;; p = p->parent) {
            if (p->node->inode == disk.number)
                return -TU_EIO;
            if (p->parent == p)
                break;
        }
    }
    return make_path(s, disk, name, &parent, out);
}

long enumerate(vfs::File& file, int64_t cookie, tunix_dirent& out) {
    if (cookie < 0)
        return -TU_EINVAL;
    auto& parent = *file.entry;
    out = {};
    out.d_reclen = sizeof(out);
    if (cookie < 2) {
        auto* p = &parent;
        if (cookie) {
            const auto& mount = *parent.node->mount;
            p = mount.root == &parent && mount.attached && mount.covered ? mount.covered->parent
                                                                         : parent.parent;
        }
        out.d_ino = p->node->inode;
        out.d_type = TU_S_IFDIR >> 12;
        out.d_off = cookie + 1;
        out.d_name[0] = '.';
        if (cookie)
            out.d_name[1] = '.';
        return 1;
    }
    auto& s = state(*parent.node);
    uint64_t cursor = uint64_t(cookie - 2);
    Entry entry;
    for (;;) {
        const auto result = s.volume.next(inode(*parent.node), cursor, entry);
        if (result <= 0)
            return result;
        if (entry.name[0] == '.' && (!entry.name[1] || (entry.name[1] == '.' && !entry.name[2])))
            continue;
        Inode disk;
        if (auto error = s.volume.inode(entry.inode, disk))
            return error;
        const unsigned expected = (disk.mode & TU_S_IFMT) == TU_S_IFREG   ? 1
                                  : (disk.mode & TU_S_IFMT) == TU_S_IFDIR ? 2
                                                                          : 7;
        if (entry.type && entry.type != expected)
            return -TU_EIO;
        out.d_ino = entry.inode;
        out.d_off = int64_t(cursor + 2);
        out.d_type = disk.mode >> 12;
        for (unsigned i = 0; (out.d_name[i] = entry.name[i]); ++i) {
        }
        return 1;
    }
}

bool authorize(const vfs::Node& node, const security::Credentials& credentials,
               unsigned requested) {
    const auto& disk = inode(node);
    return disk.access.allows(credentials, disk.mode, disk.uid, disk.gid, requested);
}

void metadata(const vfs::Node& node, tunix_stat& out) {
    const auto& disk = inode(node);
    out.st_nlink = disk.links;
    out.st_blocks = disk.sectors;
    out.st_blksize = state(node).volume.block_bytes();
    out.st_atim.tv_sec = disk.atime;
    out.st_mtim.tv_sec = disk.mtime;
    out.st_ctim.tv_sec = disk.ctime;
}

long readlink(const vfs::Node& node, char* out, size_t capacity) {
    const auto& disk = inode(node);
    if ((disk.mode & TU_S_IFMT) != TU_S_IFLNK)
        return -TU_EINVAL;
    if (disk.size > capacity)
        return -TU_ENAMETOOLONG;
    if (auto error = state(node).volume.read(disk, 0, out, disk.size))
        return error;
    return long(disk.size);
}

// The mount retains a frozen media epoch. This explicit callback admits image
// snapshots only while that immutable backing and its source path remain pinned.
long image_read(const vfs::Node& node, uint64_t offset, void* out, size_t bytes) {
    return state(node).volume.read(inode(node), offset, out, bytes);
}

const vfs::Filesystem operations{"ext2",    lookup,   enumerate, true,      false,
                                 authorize, metadata, readlink,  image_read};
}

Filesystem::~Filesystem() {
    reset();
}

long Filesystem::open(const partition::ReadOnlyView& disk, const partition::Entry& entry) {
    if (state_)
        return -TU_EBUSY;
    auto* s = allocate<State>();
    if (!s)
        return -TU_ENOMEM;
    s->mount.attached = false;
    s->mount.filesystem = &operations;
    s->mount.device = __atomic_fetch_add(&next_device, uint64_t(1), __ATOMIC_RELAXED);
    s->mount.destroy = [](vfs::Mount* p) {
        auto* s = reinterpret_cast<State*>(p);
        s->~State();
        memory::deallocate(s);
    };
    auto error = disk.slice(entry, s->view);
    if (!error)
        error = s->volume.open(s->view.reader(), s->workspace);
    state_ = s;
    Inode root;
    if (!error)
        error = s->volume.inode(2, root);
    if (!error)
        error = make_path(*s, root, "", nullptr, root_);
    if (error) {
        reset();
        return error;
    }
    s->mount.root = root_.get();
    return 0;
}

long Filesystem::attach(const vfs::Path& covered) {
    return state_ ? binding_.attach(covered, root_) : -TU_EINVAL;
}

void Filesystem::reset() {
    if (!state_)
        return;
    binding_.detach();
    auto* s = state_;
    state_ = nullptr;
    CachedInode* retired = nullptr;
    {
        Lock lock(s->mutex);
        s->closing = true;
        for (auto*& bucket : s->buckets)
            while (bucket) {
                auto* item = bucket;
                bucket = item->next;
                item->next = retired;
                retired = item;
            }
    }
    while (retired) {
        auto* item = retired;
        retired = item->next;
        vfs::release(&item->node);
    }
    root_.reset();
    vfs::release(&s->mount);
}
}
