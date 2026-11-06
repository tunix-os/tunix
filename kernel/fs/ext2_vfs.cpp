#include <kernel/file_pages.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/buffered_io.hpp>
#include <tunix/hardware_info.h>
#include <kernel/ext2_vfs.hpp>
#include <kernel/ext2.hpp>
#include <kernel/ext2_mutation.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
#include <kernel/power.hpp>
#include <new>

namespace kernel::ext2 {
namespace {
struct CachedInode {
    vfs::Node node{};
    file_pages::Source pages;
    Inode disk;
    thread::Mutex metadata;
    unsigned writers = 0, images = 0;
    CachedInode* next = nullptr;
};

struct Dentry {
    vfs::Dentry entry{};
    char name[256]{};
    Dentry* next = nullptr;
};
}

struct State {
    // Final mount retirement owns both geometry and the stable media lease.
    vfs::Mount mount{};
    partition::ReadOnlyView view;
    Workspace workspace;
    Volume readonly_volume;
    partition::WritableView writer;
    Mutator mutator;
    MutationWorkspace* mutation_workspace = nullptr;
    thread::RwLock io;
    thread::Mutex mutations; // Keeps a whole append/write reserved across faultable input copies.
    file_pages::Domain files;
    uint8_t write_buffer[65536]{}; // Serialized by mutations; never a kernel-stack allocation.
    bool writable = false;
    power::Storage power_storage{this};
    bool power_ready = false;
    unsigned orphans = 0; // Retained unlinked inodes must retire before a clean power-off.

    const Volume& volume() const {
        return writable ? mutator.volume() : readonly_volume;
    }

    ~State() {
        // Final clean-state writes must also serialize with power transition;
        // unregistering first would let a shutdown miss this last disk writer.
        power::remove(power_storage, [](void* context) {
            auto& state = *static_cast<State*>(context);
            if (state.writable)
                if (auto error = state.mutator.close())
                    state.writer.poison(error);
        });
        memory::deallocate(mutation_workspace);
    }

    thread::Mutex mutex;
    CachedInode* buckets[64]{};
    unsigned count = 0, entry_count = 0;
    Dentry* entries = nullptr;
    bool closing = false;
};

namespace {
struct Shared {
    State& state;
    thread::RwLock& lock;
    unsigned token;

    explicit Shared(State& s) : state(s), lock(s.io) {
        state.files.lock();
        if (!lock.lock_shared(token))
            debug::panic("ext2", "invalid read context");
    }

    ~Shared() {
        lock.unlock_shared(token);
        state.files.unlock();
    }
};

// Mutations reserve their operation before taking the backend I/O guard.
// Input copies may drop io while retaining that reservation; read faults never
// acquire mutations, so a write buffer may itself come from this filesystem.
struct Exclusive {
    State& state;
    bool reserve;

    explicit Exclusive(State& s, bool reservation = true) : state(s), reserve(reservation) {
        if (reserve && !state.mutations.lock())
            debug::panic("ext2", "invalid mutation reservation");
        state.files.lock();
        if (state.files.revoke_writers())
            debug::panic("file-cache", "writer revocation failed");
        if (!state.io.lock())
            debug::panic("ext2", "invalid mutation context");
    }

    ~Exclusive() {
        state.io.unlock();
        state.files.unlock();
        if (reserve)
            state.mutations.unlock();
    }
};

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

long read_at(vfs::File&, vfs::Transfer&, size_t, uint64_t);

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t offset;
    if (!vfs::position_begin(file, offset))
        return -TU_EINTR;
    const auto result = read_at(file, transfer, bytes, uint64_t(offset));
    vfs::position_end(file, result > 0 ? offset + result : offset);
    return result;
}

uint32_t timestamp() {
    // Monotonic seconds are not wall time. RTC-backed realtime is shared with libc.
    uint64_t now;
    if (!clock::realtime(now))
        debug::panic("ext2", "lost admitted wall clock");
    // ext2's on-disk timestamps are unsigned 32-bit seconds.
    return now / 1000000000 > UINT32_MAX ? UINT32_MAX : uint32_t(now / 1000000000);
}

CachedInode& cached(const vfs::Node& node) {
    return *reinterpret_cast<CachedInode*>(const_cast<vfs::Node*>(&node));
}

void publish(CachedInode& node, const Inode& disk) {
    Lock guard(node.metadata);
    node.disk = disk;
    node.pages.size = disk.size;
}

long image_begin(const vfs::Node& node, const security::Credentials* authority, unsigned access,
                 vfs::ImageMetadata& output) {
    auto& s = state(node);
    Shared io(s);
    auto& object = cached(node);
    Lock guard(object.metadata);
    const auto& disk = object.disk;
    if (object.writers)
        return -TU_ETXTBSY;
    if (authority && !disk.access.allows(*authority, disk.mode, disk.uid, disk.gid, access))
        return -TU_EACCES;
    if (object.images == UINT32_MAX)
        return -TU_EAGAIN;
    ++object.images;
    output = {disk.size, disk.mode, disk.uid, disk.gid, node.mount->nosuid};
    return 0;
}

void image_end(const vfs::Node& node) {
    auto& object = cached(node);
    Lock guard(object.metadata);
    if (!object.images)
        debug::panic("ext2", "image lease underflow");
    --object.images;
}

long open_regular(vfs::File& file, unsigned flags) {
    if ((flags & TU_O_ACCMODE) == TU_O_RDONLY)
        return 0;
    auto& s = state(*file.node);
    Shared io(s);
    auto& node = cached(*file.node);
    Lock guard(node.metadata);
    if (node.images)
        return -TU_ETXTBSY;
    if (node.writers == UINT32_MAX)
        return -TU_EAGAIN;
    ++node.writers;
    file.context = &node;
    return 0;
}

void close_regular(vfs::File& file) {
    if (!file.context)
        return;
    auto& node = *static_cast<CachedInode*>(file.context);
    Lock guard(node.metadata);
    if (!node.writers)
        debug::panic("ext2", "writer lease underflow");
    --node.writers;
}

long sync_file(vfs::File& file) {
    auto& s = state(*file.node);
    Exclusive guard(s);
    return s.mutator.sync();
}

long truncate_file(vfs::File& file, uint64_t size) {
    auto& s = state(*file.node);
    Exclusive guard(s);
    auto& node = cached(*file.node);
    {
        Lock metadata(node.metadata);
        if (node.images)
            return -TU_ETXTBSY;
    }
    if (auto error = node.pages.discard())
        return error;
    Inode changed = node.disk;
    const auto error = s.mutator.truncate(changed, size, timestamp());
    // A large shrink may finish several valid edits before an I/O error.
    publish(node, changed);
    if (auto revoke = user::revoke_file(node.pages, changed.size, 0, user::FileRevoke::truncate))
        return revoke;
    return error ? error : s.mutator.sync();
}

// All callers hold the file domain. Growth/hole allocation withdraws old
// extents first; ordinary overwrites retain the canonical resident pages.
long prepare_write(CachedInode& node, uint64_t offset, size_t bytes) {
    auto& source = node.pages;
    auto& s = state(node.node);
    bool relayout = offset > node.disk.size || bytes > node.disk.size - offset;
    for (auto page = offset / 4096; !relayout && bytes && page <= (offset + bytes - 1) / 4096;
         ++page) {
        file_pages::Layout layout;
        if (auto error = s.volume().layout(node.disk, page, layout))
            return error;
        unsigned covered = 0;
        for (unsigned i = 0; i < layout.count; ++i)
            covered += layout.extents[i].bytes;
        const auto valid =
            node.disk.size - page * 4096 < 4096 ? node.disk.size - page * 4096 : 4096;
        relayout = covered < valid;
    }
    if (relayout)
        return source.discard();
    for (auto page = offset / 4096; bytes && page <= (offset + bytes - 1) / 4096; ++page) {
        cache::Lease lease;
        if (auto error = source.acquire(page, lease))
            return error;
    }
    return 0;
}

long write_transfer(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset,
                    int64_t* final) {
    auto& s = state(*file.node);
    Lock reservation(s.mutations);
    auto& node = cached(*file.node);
    {
        Lock metadata(node.metadata);
        if (node.images)
            return -TU_ETXTBSY;
    }
    if (offset == UINT64_MAX)
        offset = node.disk.size; // Append reservation spans this entire call.
    if (offset > INT64_MAX || bytes > INT64_MAX - offset)
        return -TU_EFBIG;
    auto* buffer = s.write_buffer;
    size_t done = 0;
    long error = 0;
    while (done < bytes) {
        auto amount = bytes - done < 16 * s.volume().block_bytes() ? bytes - done
                                                                   : 16 * s.volume().block_bytes();
        if (!transfer.in(transfer.context, done, buffer, amount)) {
            error = -TU_EFAULT;
            break;
        }
        Exclusive io(s, false); // Reservation already spans this whole call.
        Inode changed = node.disk;
        if ((error = prepare_write(node, offset + done, amount)))
            break;
        const bool synchronous = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_SYNC;
        for (;;) {
            error = s.mutator.write(changed, offset + done, buffer, amount, timestamp(), false,
                                    synchronous);
            publish(node, changed); // Privilege removal can commit before staging refuses.
            if (error != -TU_E2BIG || amount <= 4096)
                break;
            // Staging overflow is pre-publication. Retry a smaller bounded edit.
            amount /= 2;
            changed = node.disk;
        }
        if (error < 0)
            break;
        done += size_t(error);
    }
    if (final && done)
        *final = int64_t(offset + done);
    return done ? long(done) : error;
}

long write_at(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset) {
    if (offset > INT64_MAX)
        return -TU_EINVAL;
    return write_transfer(file, transfer, bytes, offset, nullptr);
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t offset;
    if (!vfs::position_begin(file, offset))
        return -TU_EINTR;
    const bool append = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_APPEND;
    const auto result =
        write_transfer(file, transfer, bytes, append ? UINT64_MAX : uint64_t(offset), &offset);
    vfs::position_end(file, offset);
    return result;
}

long read_at(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset) {
    if (offset > INT64_MAX || bytes > uint64_t(INT64_MAX) - offset)
        return -TU_EINVAL;
    size_t done = 0;
    vfs::ReadBuffer storage(bytes);
    auto* buffer = storage.data();
    while (done < bytes) {
        size_t amount;
        long error;
        {
            Shared guard(state(*file.node));
            const auto& disk = inode(*file.node);
            const auto available = offset + done < disk.size ? disk.size - offset - done : 0;
            amount = bytes - done < storage.size() ? bytes - done : storage.size();
            if (available < amount)
                amount = size_t(available);
            if (!amount)
                break;
            error = cached(*file.node).pages.read(offset + done, buffer, amount);
        }
        if (error)
            return done ? long(done) : error;
        // No filesystem I/O lease survives this potentially disk-backed fault.
        if (!transfer.out(transfer.context, done, buffer, amount))
            return done ? long(done) : -TU_EFAULT;
        done += amount;
    }
    return long(done);
}

const vfs::Operations regular{
    .read = read, .write = nullptr, .ioctl = nullptr, .release = nullptr, .read_at = read_at};
const vfs::Operations mutable_regular{.read = read,
                                      .write = write,
                                      .ioctl = nullptr,
                                      .release = close_regular,
                                      .open = open_regular,
                                      .truncate = truncate_file,
                                      .sync = sync_file,
                                      .read_at = read_at,
                                      .write_at = write_at};
const vfs::Operations directory{};
const vfs::Operations mutable_directory{
    .read = nullptr, .write = nullptr, .ioctl = nullptr, .release = nullptr, .sync = sync_file};

void initialize_inode(State& s, CachedInode& object, const Inode& disk) {
    object.disk = disk;
    object.node = {&s.mount,
                   disk.number,
                   disk.mode,
                   0,
                   nullptr,
                   size_t(disk.size),
                   (disk.mode & TU_S_IFMT) == TU_S_IFREG
                       ? (s.writable ? &mutable_regular : &regular)
                       : (s.writable ? &mutable_directory : &directory)};
    object.node.metadata_lock = &object.metadata;
    object.node.uid = disk.uid;
    object.node.gid = disk.gid;
    object.node.destroy = [](vfs::Node* p) {
        auto* object = reinterpret_cast<CachedInode*>(p);
        auto& s = state(*p);
        object->pages.destroy();
        if (s.writable && !object->disk.links) {
            Exclusive io(s);
            auto error = s.mutator.drop(object->disk, timestamp());
            if (!error)
                error = s.mutator.sync();
            if (error)
                s.writer.poison(error);
            if (!s.orphans)
                debug::panic("power", "orphan accounting underflow");
            --s.orphans;
        }
        object->~CachedInode();
        memory::deallocate(object);
    };
}

void cache_inode(State& s, CachedInode& object) {
    if ((object.node.mode & TU_S_IFMT) == TU_S_IFREG) {
        object.pages.initialize(
            s.files, object.node, &object, object.disk.size,
            [](void* p, uint64_t page, file_pages::Layout& layout) {
                auto& n = *static_cast<CachedInode*>(p);
                return state(n.node).volume().layout(n.disk, page, layout);
            },
            [](void* p, uint64_t offset, const uint8_t* data, size_t bytes) -> long {
                auto& n = *static_cast<CachedInode*>(p);
                auto& s = state(n.node);
                {
                    Lock lock(n.metadata);
                    if (n.images)
                        return -TU_ETXTBSY;
                }
                if (auto error = prepare_write(n, offset, bytes))
                    return error;
                auto changed = n.disk;
                const auto result =
                    s.mutator.write(changed, offset, data, bytes, timestamp(), false, false);
                publish(n, changed);
                return result < 0 ? result : size_t(result) == bytes ? 0 : -TU_EIO;
            });
        object.node.file_source = &object.pages;
    }

    const auto bucket = object.disk.number % 64;
    vfs::retain(s.mount);
    object.next = s.buckets[bucket];
    s.buckets[bucket] = &object;
    ++s.count;
}

long intern(State& s, const Inode& disk, vfs::Node*& output) {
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
    initialize_inode(s, *prepared, disk);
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
                cache_inode(s, *prepared);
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

void initialize_entry(Dentry& d, const char* name, vfs::Dentry* parent, vfs::Node& node) {
    for (unsigned i = 0; (d.name[i] = name[i]); ++i) {
    }
    d.entry.name = d.name;
    d.entry.mutable_name = d.name;
    d.entry.node = &node;
    d.entry.parent = parent ? parent : &d.entry;
    if (parent)
        vfs::retain(*parent);
    d.entry.destroy = [](vfs::Dentry* p) {
        auto* object = reinterpret_cast<Dentry*>(p);
        object->~Dentry();
        memory::deallocate(object);
    };
}

bool same_name(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void cache_entry(State& s, Dentry& d) {
    vfs::retain(d.entry);
    d.next = s.entries;
    s.entries = &d;
    ++s.entry_count;
}

long make_path(State& s, const Inode& disk, const char* name, vfs::Dentry* parent, vfs::Path& out) {
    auto* d = allocate<Dentry>();
    if (!d)
        return -TU_ENOMEM;
    vfs::Node* node;
    if (auto error = intern(s, disk, node)) {
        memory::deallocate(d);
        return error;
    }
    initialize_entry(*d, name, parent, *node);
    auto prepared = vfs::Path::adopt(&d->entry);
    if (s.writable && parent) {
        Lock lock(s.mutex);
        for (auto* p = s.entries; p; p = p->next)
            if (p->entry.parent == parent && same_name(p->name, name)) {
                out = vfs::Path(&p->entry);
                return 0;
            }
        if (s.closing)
            return -TU_ENOENT;
        if (s.entry_count == 4096)
            return -TU_ENOSPC;
        cache_entry(s, *d);
    }
    out = static_cast<vfs::Path&&>(prepared);
    return 0;
}

// Called under the mount writer; the returned pins must retire after unlocking.
void uncache(State& s, vfs::Dentry& d, vfs::Path& retired, vfs::Node*& orphan) {
    Lock lock(s.mutex);
    auto** at = &s.entries;
    while (*at && &(*at)->entry != &d)
        at = &(*at)->next;
    if (!*at)
        debug::panic("ext2", "lost writable dentry");
    *at = (*at)->next;
    --s.entry_count;
    d.linked = false;
    retired = vfs::Path::adopt(&d);
    auto& node = cached(*d.node);
    if (!node.disk.links) {
        auto** index = &s.buckets[node.disk.number % 64];
        while (*index && *index != &node)
            index = &(*index)->next;
        if (!*index)
            debug::panic("ext2", "lost orphan inode");
        *index = node.next;
        --s.count;
        ++s.orphans;
        orphan = &node.node;
    }
}

struct Retired {
    vfs::Path entry;
    vfs::Node* node = nullptr;

    ~Retired() {
        vfs::release(node);
    }
};

long lookup(vfs::Dentry& parent, const char* name, vfs::Path& out) {
    auto& s = state(*parent.node);
    Shared guard(s);
    Inode disk;
    if (auto error = s.volume().lookup(inode(*parent.node), name, disk))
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
    Shared guard(s);
    uint64_t cursor = uint64_t(cookie - 2);
    Entry entry;
    for (;;) {
        const auto result = s.volume().next(inode(*parent.node), cursor, entry);
        if (result <= 0)
            return result;
        if (entry.name[0] == '.' && (!entry.name[1] || (entry.name[1] == '.' && !entry.name[2])))
            continue;
        Inode disk;
        if (auto error = s.volume().inode(entry.inode, disk))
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
    Lock guard(reinterpret_cast<CachedInode*>(const_cast<vfs::Node*>(&node))->metadata);
    const auto& disk = inode(node);
    return disk.access.allows(credentials, disk.mode, disk.uid, disk.gid, requested);
}

void metadata(const vfs::Node& node, tunix_stat& out) {
    const auto& disk = inode(node);
    out.st_mode = disk.mode;
    out.st_uid = disk.uid;
    out.st_gid = disk.gid;
    out.st_size = disk.size;
    out.st_nlink = disk.links;
    out.st_blocks = disk.sectors;
    out.st_blksize = state(node).volume().block_bytes();
    out.st_atim.tv_sec = disk.atime;
    out.st_mtim.tv_sec = disk.mtime;
    out.st_ctim.tv_sec = disk.ctime;
}

long readlink(const vfs::Node& node, char* out, size_t capacity) {
    Shared guard(state(node));
    const auto& disk = inode(node);
    if ((disk.mode & TU_S_IFMT) != TU_S_IFLNK)
        return -TU_EINVAL;
    if (disk.size > capacity)
        return -TU_ENAMETOOLONG;
    if (auto error = state(node).volume().read(disk, 0, out, disk.size))
        return error;
    return long(disk.size);
}

// The mount retains a frozen media epoch. This explicit callback admits image
// snapshots only while that immutable backing and its source path remain pinned.
long image_read(const vfs::Node& node, uint64_t offset, void* out, size_t bytes) {
    Shared guard(state(node));
    return state(node).volume().read(inode(node), offset, out, bytes);
}

long create(vfs::Dentry& parent, const char* name, uint32_t mode, uint32_t uid, uint32_t gid,
            unsigned mask, const char* target, vfs::Path& out) {
    auto& s = state(*parent.node);
    auto* node = allocate<CachedInode>();
    auto* d = allocate<Dentry>();
    if (!node || !d) {
        memory::deallocate(node);
        memory::deallocate(d);
        return -TU_ENOMEM;
    }
    Exclusive io(s);
    long error;
    {
        Lock index(s.mutex);
        error = s.closing ? -TU_ENOENT : s.count == 1024 || s.entry_count == 4096 ? -TU_ENOSPC : 0;
    }
    Inode p = inode(*parent.node), made;
    if (!error && !p.links)
        error = -TU_ENOENT;
    if (!error)
        error =
            s.mutator.create(p, name, uint16_t(mode), uid, gid, timestamp(), made, target, mask);
    if (error) {
        memory::deallocate(node);
        memory::deallocate(d);
        return error;
    }
    initialize_inode(s, *node, made);
    vfs::retain(node->node); // Dentry pin, separate from the inode-cache pin.
    initialize_entry(*d, name, &parent, node->node);
    {
        Lock index(s.mutex);
        cache_inode(s, *node);
        cache_entry(s, *d);
    }
    publish(cached(*parent.node), p);
    out = vfs::Path::adopt(&d->entry);
    return s.mutator.sync();
}

long remove(vfs::Dentry& parent, vfs::Dentry& target, bool directory) {
    auto& s = state(*parent.node);
    Retired retired; // Destruction follows the writer unlock.
    Exclusive io(s);
    Inode p = inode(*parent.node), node = inode(*target.node);
    if (auto error = s.mutator.unlink(p, target.name, node, directory, timestamp()))
        return error;
    publish(cached(*parent.node), p);
    publish(cached(*target.node), node);
    uncache(s, target, retired.entry, retired.node);
    return s.mutator.sync();
}

long link(vfs::Dentry& parent, const char* name, vfs::Node& target, vfs::Path& out) {
    auto& s = state(*parent.node);
    auto* d = allocate<Dentry>();
    if (!d)
        return -TU_ENOMEM;
    Exclusive io(s);
    long error;
    {
        Lock index(s.mutex);
        error = s.closing ? -TU_ENOENT : s.entry_count == 4096 ? -TU_ENOSPC : 0;
    }
    Inode p = inode(*parent.node), node = inode(target);
    if (!error && !p.links)
        error = -TU_ENOENT;
    if (!error)
        error = s.mutator.link(p, name, node, timestamp());
    if (error) {
        memory::deallocate(d);
        return error;
    }
    vfs::retain(target);
    initialize_entry(*d, name, &parent, target);
    {
        Lock index(s.mutex);
        cache_entry(s, *d);
    }
    publish(cached(*parent.node), p);
    publish(cached(target), node);
    out = vfs::Path::adopt(&d->entry);
    return s.mutator.sync();
}

long rename(vfs::Dentry& source, vfs::Dentry& destination, const char* name,
            vfs::Dentry* replacement) {
    if (replacement && source.node == replacement->node)
        return 0;
    auto& s = state(*source.node);
    Retired retired;
    vfs::Path old_parent(source.parent); // Pins ancestry while replacing its owning edge.
    Exclusive io(s);
    Inode from = inode(*source.parent->node), to = inode(*destination.node);
    Inode node = inode(*source.node), victim;
    if (auto error = s.mutator.rename(from, source.name, to, name, node, victim, timestamp()))
        return error;
    publish(cached(*source.parent->node), from);
    publish(cached(*destination.node), to);
    publish(cached(*source.node), node);
    if (replacement) {
        publish(cached(*replacement->node), victim);
        uncache(s, *replacement, retired.entry, retired.node);
    }
    vfs::retain(destination);
    auto* previous = source.parent;
    source.parent = &destination;
    for (unsigned i = 0; (source.mutable_name[i] = name[i]); ++i) {
    }
    vfs::release(previous); // old_parent retains it until after the I/O lock.
    return s.mutator.sync();
}

long attributes(vfs::Node& target, const vfs::Attributes& value) {
    if ((target.mode & TU_S_IFMT) == TU_S_IFLNK && (value.fields & vfs::Attributes::mode_bit))
        return -TU_ENOTSUP;
    auto& s = state(target);
    Exclusive io(s);
    auto& object = cached(target);
    {
        Lock metadata(object.metadata);
        if (object.images && (value.fields & 3))
            return -TU_ETXTBSY;
    }
    Inode node = object.disk;
    uint16_t mode = value.fields & vfs::Attributes::mode_bit
                        ? uint16_t((node.mode & TU_S_IFMT) | (value.mode & 07777))
                        : node.mode;
    uint32_t uid = node.uid, gid = node.gid;
    if (value.fields & vfs::Attributes::owner_bit) {
        if (value.uid != UINT32_MAX)
            uid = value.uid;
        if (value.gid != UINT32_MAX)
            gid = value.gid;
        mode &= ~06000u;
    }
    auto error = s.mutator.metadata(
        node, mode, uid, gid,
        (value.fields & vfs::Attributes::times_bit) && !(value.fields & vfs::Attributes::atime_omit)
            ? value.atime
            : node.atime,
        (value.fields & vfs::Attributes::times_bit) && !(value.fields & vfs::Attributes::mtime_omit)
            ? value.mtime
            : node.mtime,
        timestamp());
    if (error)
        return error;
    publish(object, node);
    return s.mutator.sync();
}

long acl(vfs::Node& target, bool defaults, security::PosixAcl& value, bool set, bool clear_setgid) {
    auto& s = state(target);
    if ((target.mode & TU_S_IFMT) == TU_S_IFLNK || (defaults && !vfs::directory(target)))
        return -TU_ENOTSUP;
    if (!set) {
        Lock metadata(cached(target).metadata);
        value = defaults ? inode(target).defaults : inode(target).access;
        if (!defaults && !value.count)
            value = security::PosixAcl::from_mode(inode(target).mode);
        return 0;
    }
    if (!s.writable)
        return -TU_EROFS;
    Exclusive io(s);
    auto& object = cached(target);
    {
        Lock metadata(object.metadata);
        if (object.images)
            return -TU_ETXTBSY;
    }
    Inode node = object.disk;
    if (clear_setgid && !defaults)
        node.mode &= ~02000u;
    if (auto error = s.mutator.acl(node, defaults, value, timestamp()))
        return error;
    publish(object, node);
    return s.mutator.sync();
}

const vfs::Mutations mutations{create, remove, link, rename, attributes};

const vfs::Filesystem operations{"ext2",    lookup,     enumerate, true,       false,
                                 authorize, metadata,   readlink,  image_read, image_begin,
                                 image_end, &mutations, acl};
const vfs::Filesystem writable_operations{"ext2",    lookup,     enumerate, true,       true,
                                          authorize, metadata,   readlink,  image_read, image_begin,
                                          image_end, &mutations, acl};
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
        s->files.bind(s->view, s->mutations);
    if (!error)
        error = s->readonly_volume.open(s->view.reader(), s->workspace);
    state_ = s;
    Inode root;
    if (!error)
        error = s->volume().inode(2, root);
    if (!error)
        error = make_path(*s, root, "", nullptr, root_);
    if (error) {
        reset();
        return error;
    }
    s->mount.root = root_.get();
    return 0;
}

long Filesystem::open_writable(const block::Device& device, unsigned number, bool nosuid) {
    uint64_t wall;
    if (!clock::realtime(wall) || wall / 1000000000 > UINT32_MAX)
        return -TU_EOVERFLOW;
    if (state_)
        return -TU_EBUSY;
    auto* s = allocate<State>();
    if (!s)
        return -TU_ENOMEM;
    s->mount.attached = false;
    s->mount.nosuid = nosuid;
    s->mount.read_only = false;
    s->mount.filesystem = &writable_operations;
    s->mount.device = __atomic_fetch_add(&next_device, uint64_t(1), __ATOMIC_RELAXED);
    s->mount.destroy = [](vfs::Mount* p) {
        auto* s = reinterpret_cast<State*>(p);
        s->~State();
        memory::deallocate(s);
    };
    state_ = s;

    // Enroll before the first on-disk mutation. Power requests refuse while
    // construction is incomplete, rather than missing an unregistered writer.
    s->power_storage = {
        s,
        [](void* context) -> long {
            auto& state = *static_cast<State*>(context);
            if (!state.mutations.lock())
                return -TU_EINTR;
            state.files.lock();
            if (!state.io.lock()) {
                state.files.unlock();
                state.mutations.unlock();
                return -TU_EINTR;
            }
            const auto error =
                !state.power_ready || state.orphans ? -TU_EBUSY : state.mutator.sync();
            if (error) {
                state.io.unlock();
                state.files.unlock();
                state.mutations.unlock();
                return error;
            }
            return 0; // Keep exclusion through the firmware transition.
        },
        [](void* context) {
            auto& s = *static_cast<State*>(context);
            s.io.unlock();
            s.files.unlock();
            s.mutations.unlock();
        },
        [](void* context) { return static_cast<State*>(context)->mutator.close(); }};
    if (!power::add(s->power_storage)) {
        reset();
        return -TU_ENOSPC;
    }

    struct Discovery {
        partition::Workspace workspace;
        partition::Catalog catalog;
    };

    auto* discovery = allocate<Discovery>();
    long error = discovery ? s->writer.open_disk(device) : -TU_ENOMEM;
    if (!error &&
        s->writer.discover(discovery->workspace, discovery->catalog) != partition::Error::none)
        error = -TU_EINVAL;
    if (!error) {
        const partition::Entry* selected = nullptr;
        for (unsigned i = 0; i < discovery->catalog.count; ++i)
            if (discovery->catalog.entries[i].number == number)
                selected = &discovery->catalog.entries[i];
        error = selected ? s->writer.select(*selected) : -TU_ENOENT;
    }
    memory::deallocate(discovery);
    if (!error)
        s->files.bind(s->writer, s->mutations);
    if (!error) {
        s->mutation_workspace = allocate<MutationWorkspace>();
        if (!s->mutation_workspace)
            error = -TU_ENOMEM;
    }
    if (!error)
        error = s->mutator.open(
            {s->writer.reader(), &s->writer,
             [](void* p, uint64_t offset, const void* data, size_t bytes) {
                 return static_cast<partition::WritableView*>(p)->write(offset, data, bytes);
             },
             [](void* p) { return static_cast<partition::WritableView*>(p)->flush(); },
             [](void* p, long error) { static_cast<partition::WritableView*>(p)->poison(error); },
             [](void* p, unsigned pages) {
                 return static_cast<partition::WritableView*>(p)->begin_edit(pages);
             },
             [](void* p) { static_cast<partition::WritableView*>(p)->end_edit(); }, !TUNIX_FS_SYNC},
            s->workspace, *s->mutation_workspace);
    if (!error)
        s->writable = true;
    Inode root;
    if (!error)
        error = s->volume().inode(2, root);
    if (!error)
        error = make_path(*s, root, "", nullptr, root_);
    if (error) {
        reset();
        return error;
    }
    s->mount.root = root_.get();
    s->mount.storage_observation = s->writer.describe_filesystem(TU_FS_EXT2, s->mount.device);
    {
        Exclusive io(*s);
        s->power_ready = true;
    }
    return 0;
}

long Filesystem::attach(const vfs::Path& covered) {
    return state_ ? binding_.attach(covered, root_) : -TU_EINVAL;
}

long Filesystem::close() {
    if (!state_)
        return 0;
    auto error = binding_.detach_if(
        [](void* context, unsigned binding) -> long {
            auto& s = *static_cast<State*>(context);
            Exclusive io(s);
            Lock index(s.mutex);
            // Cache ownership is known exactly while topology and I/O are excluded.
            // An orphan inode, open FD/image, cwd, or nested mount contributes an
            // additional pin. Never detach first and discover a busy mount afterward.
            if (__atomic_load_n(&s.mount.references, __ATOMIC_ACQUIRE) != s.count + 1)
                return -TU_EBUSY;
            auto references = [&](vfs::Dentry& d, unsigned owners) {
                if (vfs::mountpoint(d))
                    return false;
                for (auto* e = s.entries; e; e = e->next)
                    if (e->entry.parent == &d)
                        ++owners;
                return __atomic_load_n(&d.references, __ATOMIC_ACQUIRE) == owners;
            };
            if (!references(*s.mount.root, 1 + binding))
                return -TU_EBUSY;
            for (auto* d = s.entries; d; d = d->next)
                if (!references(d->entry, 1))
                    return -TU_EBUSY;
            for (auto* bucket : s.buckets)
                for (auto* n = bucket; n; n = n->next) {
                    unsigned owners = 1 + unsigned(s.mount.root->node == &n->node);
                    for (auto* d = s.entries; d; d = d->next)
                        owners += d->entry.node == &n->node;
                    if (__atomic_load_n(&n->node.references, __ATOMIC_ACQUIRE) != owners)
                        return -TU_EBUSY;
                }
            if (s.writable)
                if (auto e = s.mutator.close())
                    return e;
            // Keep media ownership until normal final object reclamation below.
            s.closing = true;
            return 0;
        },
        state_);
    if (!error)
        reset();
    return error;
}

void Filesystem::reset() {
    if (!state_)
        return;
    binding_.detach();
    auto* s = state_;
    state_ = nullptr;
    CachedInode* retired = nullptr;
    Dentry* entries;
    {
        Lock lock(s->mutex);
        s->closing = true;
        entries = s->entries;
        s->entries = nullptr;
        for (auto*& bucket : s->buckets)
            while (bucket) {
                auto* item = bucket;
                bucket = item->next;
                item->next = retired;
                retired = item;
            }
    }
    while (entries) {
        auto* item = entries;
        entries = item->next;
        vfs::release(&item->entry);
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
