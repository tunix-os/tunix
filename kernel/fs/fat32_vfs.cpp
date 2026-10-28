#include <kernel/fat32_vfs.hpp>
#include <kernel/fat32.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::fat32 {
namespace {
constexpr unsigned inode_limit = 1024;

struct Inode {
    vfs::Node node{};
    Entry entry;
    Inode* next = nullptr;
};

struct Dentry {
    vfs::Dentry entry{};
    char name[256]{};
};
}

struct State {
    vfs::Mount mount{}; // Must be first; final mount retirement owns this object.
    partition::ReadOnlyView view;
    Volume volume;
    thread::Mutex mutex;
    Inode* buckets[64]{};
    unsigned count = 0;
    bool closing = false;
};

namespace {
uint64_t next_device = 0x10000;

struct Lock {
    thread::Mutex& mutex;

    Lock(thread::Mutex& m) : mutex(m) {
        if (!mutex.lock())
            debug::panic("fat32", "invalid inode context");
    }

    ~Lock() {
        mutex.unlock();
    }
};

template <class T> T* allocate() {
    void* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

State& state(const vfs::Node& node) {
    return *reinterpret_cast<State*>(node.mount);
}

Inode& inode(const vfs::Node& node) {
    return *reinterpret_cast<Inode*>(const_cast<vfs::Node*>(&node));
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t offset;
    if (!vfs::position_begin(file, offset))
        return -TU_EINTR;
    auto* cursor = static_cast<Volume::ReadCursor*>(file.context);
    if (!cursor) {
        cursor = allocate<Volume::ReadCursor>();
        if (!cursor) {
            vfs::position_end(file, offset);
            return -TU_ENOMEM;
        }
        file.context = cursor;
    }
    const auto& info = inode(*file.node).entry;
    const auto available = uint64_t(offset) < info.size ? info.size - uint64_t(offset) : 0;
    const auto total = bytes < available ? bytes : available;
    size_t done = 0;
    long error = 0;
    uint8_t buffer[4096];
    while (done < total) {
        const auto count = total - done < sizeof(buffer) ? total - done : sizeof(buffer);
        error = state(*file.node).volume.read(info, uint64_t(offset) + done, buffer, count, cursor);
        if (error)
            break;
        if (!transfer.out(transfer.context, done, buffer, count)) {
            error = -TU_EFAULT;
            break;
        }
        done += count;
    }
    vfs::position_end(file, offset + int64_t(done));
    return done ? long(done) : error;
}

const vfs::Operations file_operations{read, nullptr, nullptr, [](vfs::File& file) {
                                          if (auto* cursor =
                                                  static_cast<Volume::ReadCursor*>(file.context)) {
                                              cursor->~ReadCursor();
                                              memory::deallocate(cursor);
                                          }
                                      }};

struct DirectoryCursor {
    Volume::Cursor cursor;
    int64_t expected = -1;
};

const vfs::Operations directory_operations{
    nullptr, nullptr, nullptr, [](vfs::File& file) {
        if (auto* cursor = static_cast<DirectoryCursor*>(file.context)) {
            cursor->~DirectoryCursor();
            memory::deallocate(cursor);
        }
    }};

// The kernel mount owner holds one cache reference per inode while published.
// Individual paths own their own pins; reset drops cache owners outside the lock.
long intern(State& s, const Entry& entry, vfs::Node*& output) {
    const auto bucket = entry.identity % 64;
    auto find = [&]() {
        for (auto* item = s.buckets[bucket]; item; item = item->next) {
            if (item->entry.identity == entry.identity) {
                vfs::retain(item->node);
                output = &item->node;
                return true;
            }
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

    // Allocate outside the index lock, then recheck for concurrent publication.
    auto* prepared = allocate<Inode>();
    if (!prepared)
        return -TU_ENOMEM;
    prepared->entry = entry;
    prepared->node = {&s.mount,
                      entry.identity,
                      uint32_t((entry.directory() ? TU_S_IFDIR | 0555 : TU_S_IFREG | 0444)),
                      0,
                      nullptr,
                      entry.size,
                      entry.directory() ? &directory_operations : &file_operations};
    prepared->node.destroy = [](vfs::Node* node) {
        auto* object = reinterpret_cast<Inode*>(node);
        object->~Inode();
        memory::deallocate(object);
    };
    long error = 0;
    bool published = false;
    {
        Lock lock(s.mutex);
        if (s.closing)
            error = -TU_ENOENT;
        else if (!find()) {
            if (s.count == inode_limit)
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
        prepared->~Inode();
        memory::deallocate(prepared);
    }
    return error;
}

long make_path(State& s, const Entry& info, vfs::Dentry* parent, vfs::Path& output) {
    auto* prepared = allocate<Dentry>();
    if (!prepared)
        return -TU_ENOMEM;
    vfs::Node* node;
    const auto error = intern(s, info, node);
    if (error) {
        prepared->~Dentry();
        memory::deallocate(prepared);
        return error;
    }
    for (unsigned i = 0; (prepared->name[i] = info.name[i]); ++i) {
    }
    prepared->entry.name = prepared->name;
    prepared->entry.node = node; // Consume intern's returned reference.
    prepared->entry.parent = parent ? parent : &prepared->entry;
    if (parent)
        vfs::retain(*parent);
    prepared->entry.destroy = [](vfs::Dentry* entry) {
        auto* object = reinterpret_cast<Dentry*>(entry);
        object->~Dentry();
        memory::deallocate(object);
    };
    output = vfs::Path::adopt(&prepared->entry);
    return 0;
}

long lookup(vfs::Dentry& parent, const char* name, vfs::Path& output) {
    auto& s = state(*parent.node);
    Entry found;
    if (auto error = s.volume.lookup(inode(*parent.node).entry, name, found))
        return error;
    // FAT has no directory hard links. Reject ancestor cycles even if the
    // attacker gives the entry a fresh physical slot (and therefore inode ID).
    if (found.directory()) {
        for (auto* p = &parent;; p = p->parent) {
            if (inode(*p->node).entry.cluster == found.cluster)
                return -TU_EIO;
            if (p->parent == p)
                break;
        }
    }
    return make_path(s, found, &parent, output);
}

long enumerate(vfs::File& file, int64_t cookie, tunix_dirent& output) {
    auto& parent = *file.entry;
    if (cookie < 0)
        return -TU_EINVAL;
    output = {};
    output.d_reclen = sizeof(output);
    if (cookie < 2) {
        auto* item = &parent;
        if (cookie) {
            const auto& mount = *parent.node->mount;
            item = mount.root == &parent && mount.covered && mount.attached ? mount.covered->parent
                                                                            : parent.parent;
        }
        output.d_ino = item->node->inode;
        output.d_type = TU_S_IFDIR >> 12;
        output.d_off = cookie + 1;
        output.d_name[0] = '.';
        if (cookie)
            output.d_name[1] = '.';
        return 1;
    }
    auto& s = state(*parent.node);
    auto* saved = static_cast<DirectoryCursor*>(file.context);
    if (!saved) {
        saved = allocate<DirectoryCursor>();
        if (!saved)
            return -TU_ENOMEM;
        file.context = saved;
    }
    if (saved->expected != cookie) {
        if (auto error = s.volume.begin(inode(*parent.node).entry, saved->cursor))
            return error;
    }
    auto& cursor = saved->cursor;
    saved->expected = cookie;
    Entry entry;
    for (;;) {
        auto result = s.volume.next(cursor, entry);
        if (result < 0) {
            saved->expected = -1;
            return result;
        }
        if (!result)
            return result;
        if (cursor.cookie + 2 <= uint64_t(cookie))
            continue;
        output.d_ino = entry.identity;
        output.d_off = int64_t(cursor.cookie + 2);
        saved->expected = output.d_off;
        output.d_type = (entry.directory() ? TU_S_IFDIR : TU_S_IFREG) >> 12;
        for (unsigned i = 0; (output.d_name[i] = entry.name[i]); ++i) {
        }
        return 1;
    }
}

const vfs::Filesystem operations{"fat32", lookup, enumerate, true};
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
    s->mount.destroy = [](vfs::Mount* mount) {
        auto* object = reinterpret_cast<State*>(mount);
        object->~State();
        memory::deallocate(object);
    };
    auto error = disk.slice(entry, s->view);
    if (!error)
        error = s->volume.open(s->view.reader());
    state_ = s; // Rollback and successful teardown use the same owner path.
    if (!error)
        error = make_path(*s, s->volume.root(), nullptr, root_);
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
    Inode* retired = nullptr;
    {
        Lock lock(s->mutex);
        s->closing = true;
        for (auto*& bucket : s->buckets) {
            while (bucket) {
                auto* item = bucket;
                bucket = item->next;
                item->next = retired;
                retired = item;
            }
        }
    }
    while (retired) {
        auto* item = retired;
        retired = item->next;
        vfs::release(&item->node);
    }
    root_.reset();
    vfs::release(&s->mount); // Surviving paths keep the read-only media view alive.
}
}
