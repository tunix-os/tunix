#include <kernel/file_pages.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/metadata_cache.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/buffered_io.hpp>
#include <tunix/hardware_info.h>
#include <kernel/fat32_vfs.hpp>
#include <kernel/fat32.hpp>
#include <kernel/fat32_mutation.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
#include <kernel/power.hpp>
#include <new>

namespace kernel::fat32 {
namespace {
// Stable mount-local identity outlives a reclaimable inode. Directory-slot keys
// move on rename; the visible number does not. Unlink removes the key forever.
struct Identity {
    uint64_t key = 0, number = 0;
    Identity* next = nullptr;
};

struct CachedInode {
    vfs::Node node{};
    file_pages::Source pages;
    Entry disk;
    Volume::ReadCursor read_cursor{};
    thread::Mutex metadata;

    CachedInode* next = nullptr;
    Identity* reserved_identity = nullptr;
    Identity* identity_record = nullptr;

    ~CachedInode() {
        memory::deallocate(reserved_identity);
    }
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
    Volume readonly_volume;
    partition::WritableView writer;
    Mutator mutator;
    MutationWorkspace* mutation_workspace = nullptr;
    thread::RwLock io;
    thread::Mutex mutations; // Keeps a whole append/write reserved across faultable input copies.
    file_pages::Domain files;
    uint8_t write_buffer[65536]{}; // Serialized by mutations; never a kernel-stack allocation.
    bool writable = false;
    bool free_valid = false;
    uint32_t readonly_free = 0;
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
        for (auto* bucket : identities)
            while (bucket) {
                auto* old = bucket;
                bucket = old->next;
                memory::deallocate(old);
            }
    }

    thread::Mutex mutex;
    CachedInode* buckets[64]{};
    unsigned count = 0, entry_count = 0;
    uint64_t next_inode = 2, revision = 0;
    Identity* identities[64]{};
    unsigned identity_count = 0;
    Policy policy{};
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
            debug::panic("fat32", "invalid read context");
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
            debug::panic("fat32", "invalid mutation reservation");
        state.files.lock();
        if (state.files.revoke_writers())
            debug::panic("file-cache", "writer revocation failed");
        if (!state.io.lock())
            debug::panic("fat32", "invalid mutation context");
    }

    ~Exclusive() {
        state.io.unlock();
        state.files.unlock();
        if (reserve)
            state.mutations.unlock();
    }
};


struct Lock {
    thread::Mutex& mutex;

    Lock(thread::Mutex& m) : mutex(m) {
        if (!m.lock())
            debug::panic("fat32", "invalid inode context");
    }

    ~Lock() {
        mutex.unlock();
    }
};

template <class T> T* allocate() {
    auto* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

CachedInode* allocate_inode() {
    auto* node = allocate<CachedInode>();
    if (!node)
        return nullptr;
    node->reserved_identity = allocate<Identity>();
    if (!node->reserved_identity) {
        node->~CachedInode();
        memory::deallocate(node);
        return nullptr;
    }
    return node;
}

const Entry& inode(const vfs::Node& node) {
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
        debug::panic("fat32", "lost admitted wall clock");
    // fat32's on-disk timestamps are unsigned 32-bit seconds.
    return now / 1000000000 > UINT32_MAX ? UINT32_MAX : uint32_t(now / 1000000000);
}

CachedInode& cached(const vfs::Node& node) {
    return *reinterpret_cast<CachedInode*>(const_cast<vfs::Node*>(&node));
}

void publish(CachedInode& node, const Entry& disk) {
    Lock guard(node.metadata);
    node.disk = disk;
    node.pages.size = disk.size;
    node.read_cursor = {};
}

long sync_file_impl(vfs::File& file, vfs::SyncIntent intent) {
    auto& s = state(*file.node);
    Exclusive guard(s);
    auto& node = cached(*file.node);
    if (node.disk.directory())
        return s.mutator.sync();
    // Unlink already persisted the directory deletion. Do not follow a reused
    // short-entry slot when synchronizing a retained unlinked description.
    return node.pages.sync(node.disk.linked ? node.disk.identity - 2 : 0,
                           node.disk.linked ? 32 : 0, intent);
}

long sync_file(vfs::File& file, vfs::SyncIntent intent) {
    const auto result = sync_file_impl(file, intent);
    const auto observed = state(*file.node).files.backing()->errors.observe(file.writeback_error_seen);
    return result ? result : observed; // Observation never repairs a poisoned backend.
}

long truncate_file(vfs::File& file, uint64_t size) {
    if (size > UINT32_MAX)
        return -TU_EFBIG;
    auto& s = state(*file.node);
    Exclusive guard(s);
    auto& node = cached(*file.node);
    // Preserve cache pages wholly before the changed EOF. The boundary page
    // must retire too: shrinking zeroes its tail and growth can change its map.
    const auto first = (size < node.disk.size ? size : node.disk.size) / 4096;
    if (auto error = node.pages.retire_range(first, UINT64_MAX - first))
        return error;
    Entry changed = node.disk;
    const auto error = s.mutator.truncate(changed, size, timestamp());
    // A large shrink may finish several valid edits before an I/O error.
    publish(node, changed);
    if (auto revoke = user::revoke_file(node.pages, changed.size, 0, user::FileRevoke::truncate))
        return revoke;
    return error ? error : s.mutator.sync();
}

// Shared range preparation preserves unaffected canonical pages for both disk formats.
long prepare_write(CachedInode& node, uint64_t offset, size_t bytes) {
    return node.pages.prepare_write(offset, bytes);
}

long write_transfer(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset,
                    int64_t* final) {
    auto& s = state(*file.node);
    Lock reservation(s.mutations);
    auto& node = cached(*file.node);
    if (offset == UINT64_MAX)
        offset = node.disk.size; // Append reservation spans this entire call.
    if (offset > INT64_MAX || bytes > INT64_MAX - offset)
        return -TU_EFBIG;
    auto* buffer = s.write_buffer;
    size_t done = 0;
    long error = 0;
    while (done < bytes) {
        auto amount = bytes - done < sizeof(s.write_buffer) ? bytes - done : sizeof(s.write_buffer);
        if (!transfer.in(transfer.context, done, buffer, amount)) {
            error = -TU_EFAULT;
            break;
        }
        Exclusive io(s, false); // Reservation already spans this whole call.
        Entry changed = node.disk;
        if ((error = prepare_write(node, offset + done, amount)))
            break;
        const bool synchronous = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_SYNC;
        for (;;) {
            error =
                s.mutator.write(changed, offset + done, buffer, amount, timestamp(), synchronous);
            publish(node, changed); // Growth may commit before a later staging refusal.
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
long open_mutable(vfs::File& file, unsigned) {
    file.writeback_error_seen = state(*file.node).files.backing()->errors.sample();
    return 0;
}
const vfs::Operations mutable_regular{.read = read,
                                      .write = write,
                                      .ioctl = nullptr,
                                      .release = nullptr,
                                      .open = open_mutable,
                                      .truncate = truncate_file,
                                      .sync = sync_file,
                                      .read_at = read_at,
                                      .write_at = write_at};
void release_directory(vfs::File&);
const vfs::Operations directory{nullptr, nullptr, nullptr, release_directory};
const vfs::Operations mutable_directory{.read = nullptr,
                                        .write = nullptr,
                                        .ioctl = nullptr,
                                        .release = release_directory,
                                        .open = open_mutable,
                                        .sync = sync_file};

uint32_t mode(State& s, const Entry& disk) {
    unsigned permissions =
        disk.directory() ? 0777 & ~s.policy.directory_mask : 0666 & ~s.policy.file_mask;
    if (!s.writable || (disk.attributes & 1))
        permissions &= ~0222;
    return (disk.directory() ? TU_S_IFDIR : TU_S_IFREG) | permissions;
}

void initialize_inode(State& s, CachedInode& object, const Entry& disk) {
    object.disk = disk;
    object.node = {&s.mount,
                   disk.identity,
                   mode(s, disk),
                   0,
                   nullptr,
                   size_t(disk.size),
                   !disk.directory() ? (s.writable ? &mutable_regular : &regular)
                                     : (s.writable ? &mutable_directory : &directory)};
    object.node.metadata_lock = &object.metadata;
    object.node.uid = s.policy.uid;
    object.node.gid = s.policy.gid;
    object.node.destroy = [](vfs::Node* p) {
        auto* object = reinterpret_cast<CachedInode*>(p);
        auto& s = state(*p);
        object->pages.destroy();
        if (s.writable && !object->disk.linked) {
            Exclusive io(s);
            auto error = s.mutator.drop(object->disk);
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
                if (auto error = prepare_write(n, offset, bytes))
                    return error;
                auto changed = n.disk;
                const auto result =
                    s.mutator.write(changed, offset, data, bytes, timestamp(), false);
                publish(n, changed);
                return result < 0 ? result : size_t(result) == bytes ? 0 : -TU_EIO;
            });
        object.node.file_source = &object.pages;
    }

    const auto bucket = object.disk.identity % 64;
    if (s.writable && object.disk.identity != 1) {
        auto* record = s.identities[bucket];
        while (record && record->key != object.disk.identity)
            record = record->next;
        if (!record) {
            record = object.reserved_identity;
            object.reserved_identity = nullptr;
            *record = {object.disk.identity, s.next_inode++, s.identities[bucket]};
            s.identities[bucket] = record;
            ++s.identity_count;
        }
        object.identity_record = record;
        object.node.inode = record->number;
    }
    memory::deallocate(object.reserved_identity);
    object.reserved_identity = nullptr;
    vfs::retain(s.mount);
    object.next = s.buckets[bucket];
    s.buckets[bucket] = &object;
    ++s.count;
}

bool known_identity(const State& s, uint64_t key) {
    for (auto* record = s.identities[key % 64]; record; record = record->next)
        if (record->key == key)
            return true;
    return key == 1;
}

long intern(State& s, const Entry& disk, vfs::Node*& output) {
    const auto bucket = disk.identity % 64;
    auto find = [&]() {
        for (auto* p = s.buckets[bucket]; p; p = p->next)
            if (p->disk.identity == disk.identity) {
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
    auto* prepared = allocate_inode();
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
            if (s.count == 1024 || ((s.identity_count == 65536 || s.next_inode == UINT64_MAX) &&
                                    !known_identity(s, disk.identity)))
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

void cache_entry(State& s, Dentry& d) {
    vfs::retain(d.entry);
    d.next = s.entries;
    s.entries = &d;
    ++s.entry_count;
}

long make_path(State& s, const Entry& disk, const char* name, vfs::Dentry* parent, vfs::Path& out) {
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
    // Stable names are required for namespace covers on read-only media too.
    // Short and long aliases converge on the same interned inode/dentry.
    if (parent) {
        Lock lock(s.mutex);
        for (auto* p = s.entries; p; p = p->next)
            if (p->entry.parent == parent && p->entry.node == node) {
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
        debug::panic("fat32", "lost writable dentry");
    *at = (*at)->next;
    --s.entry_count;
    d.linked = false;
    retired = vfs::Path::adopt(&d);
    auto& node = cached(*d.node);
    if (!node.disk.linked) {
        if (node.identity_record) {
            auto** id = &s.identities[node.disk.identity % 64];
            while (*id != node.identity_record)
                id = &(*id)->next;
            auto* retired_id = *id;
            *id = retired_id->next;
            node.identity_record = nullptr;
            --s.identity_count;
            memory::deallocate(retired_id);
        }

        auto** index = &s.buckets[node.disk.identity % 64];
        while (*index && *index != &node)
            index = &(*index)->next;
        if (!*index)
            debug::panic("fat32", "lost orphan inode");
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
    vfs::prune_metadata(s, [](const CachedInode& item) { return item.disk.linked; });
    Shared io(s);
    Entry disk;
    if (auto e = s.volume().lookup(inode(*parent.node), name, disk))
        return e;
    if (disk.directory())
        for (auto* p = &parent;; p = p->parent) {
            if (inode(*p->node).cluster == disk.cluster)
                return -TU_EIO;
            if (p == p->parent)
                break;
        }
    return make_path(s, disk, disk.name, &parent, out);
}

struct DirectoryCursor {
    Volume::Cursor cursor;
    int64_t expected = -1;
    uint64_t revision = 0;
};

void release_directory(vfs::File& file) {
    auto* cursor = static_cast<DirectoryCursor*>(file.context);
    if (cursor) {
        cursor->~DirectoryCursor();
        memory::deallocate(cursor);
    }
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
    Shared io(s);
    auto* saved = static_cast<DirectoryCursor*>(file.context);
    if (!saved) {
        saved = allocate<DirectoryCursor>();
        if (!saved)
            return -TU_ENOMEM;
        file.context = saved;
    }
    if (saved->expected != cookie || saved->revision != s.revision) {
        if (auto error = s.volume().begin(inode(*parent.node), saved->cursor))
            return error;
    }
    saved->revision = s.revision;
    auto& cursor = saved->cursor;
    saved->expected = cookie;
    Entry entry;
    for (;;) {
        auto result = s.volume().next(cursor, entry);
        if (result < 0) {
            saved->expected = -1;
            return result;
        }
        if (!result)
            return result;
        if (cursor.cookie + 2 <= uint64_t(cookie))
            continue;
        if (s.writable) {
            entry.directory_cluster = inode(*parent.node).cluster;
            vfs::Node* node;
            if (auto e = intern(s, entry, node))
                return e;
            output.d_ino = node->inode;
            vfs::release(node);
        } else
            output.d_ino = entry.identity;
        output.d_off = int64_t(cursor.cookie + 2);
        saved->expected = output.d_off;
        output.d_type = (entry.directory() ? TU_S_IFDIR : TU_S_IFREG) >> 12;
        for (unsigned i = 0; (output.d_name[i] = entry.name[i]); ++i) {
        }
        return 1;
    }
}

void metadata(const vfs::Node& node, tunix_stat& out) {
    const auto& disk = inode(node);
    auto& s = state(node);
    out.st_mode = mode(s, disk);
    out.st_uid = s.policy.uid;
    out.st_gid = s.policy.gid;
    out.st_size = disk.size;
    out.st_nlink = disk.linked ? 1 : 0;
    out.st_blksize = s.volume().cluster_bytes();
    out.st_blocks =
        (uint64_t(disk.size) + out.st_blksize - 1) / out.st_blksize * (out.st_blksize / 512);
}

long create(vfs::Dentry& parent, const char* name, uint32_t mode, uint32_t uid, uint32_t gid,
            unsigned mask, const char* target, vfs::Path& out) {
    (void)uid;
    (void)gid;
    (void)mask;
    if (target || ((mode & TU_S_IFMT) != TU_S_IFREG && (mode & TU_S_IFMT) != TU_S_IFDIR))
        return -TU_ENOTSUP;
    auto& s = state(*parent.node);
    vfs::prune_metadata(s, [](const CachedInode& item) { return item.disk.linked; });
    auto* node = allocate_inode();
    auto* d = allocate<Dentry>();
    if (!node || !d) {
        if (node) {
            node->~CachedInode();
            memory::deallocate(node);
        }
        memory::deallocate(d);
        return -TU_ENOMEM;
    }
    Exclusive io(s);
    long error;
    {
        Lock index(s.mutex);
        error = s.closing ? -TU_ENOENT
                : s.count == 1024 || s.entry_count == 4096 || s.identity_count == 65536 ||
                        s.next_inode == UINT64_MAX
                    ? -TU_ENOSPC
                    : 0;
    }
    Entry p = inode(*parent.node), made;
    if (!error && !p.linked)
        error = -TU_ENOENT;
    if (!error)
        error = s.mutator.create(p, name, (mode & TU_S_IFMT) == TU_S_IFDIR, timestamp(), made);
    if (error) {
        if (node) {
            node->~CachedInode();
            memory::deallocate(node);
        }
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
    ++s.revision;
    return s.mutator.sync();
}

long remove(vfs::Dentry& parent, vfs::Dentry& target, bool directory) {
    auto& s = state(*parent.node);
    Retired retired; // Destruction follows the writer unlock.
    Exclusive io(s);
    Entry p = inode(*parent.node), node = inode(*target.node);
    if (auto error = s.mutator.unlink(p, node, directory, timestamp()))
        return error;
    publish(cached(*parent.node), p);
    publish(cached(*target.node), node);
    uncache(s, target, retired.entry, retired.node);
    ++s.revision;
    return s.mutator.sync();
}

long rename(vfs::Dentry& source, vfs::Dentry& destination, const char* name,
            vfs::Dentry* replacement) {
    auto& s = state(*source.node);
    Retired retired;
    vfs::Path old_parent(source.parent);
    Exclusive io(s);
    Entry from = inode(*source.parent->node), to = inode(*destination.node);
    Entry node = inode(*source.node), victim;
    if (auto e = s.mutator.rename(from, node, to, name, victim, timestamp()))
        return e;
    // Retire the victim using its old slot before rehashing a reused source slot.
    if (replacement && replacement->node != source.node) {
        publish(cached(*replacement->node), victim);
        uncache(s, *replacement, retired.entry, retired.node);
    }
    auto& object = cached(*source.node);
    {
        Lock index(s.mutex);
        auto** at = &s.buckets[object.disk.identity % 64];
        while (*at && *at != &object)
            at = &(*at)->next;
        if (!*at)
            debug::panic("fat32", "lost renamed inode");
        *at = object.next;
        if (auto* record = object.identity_record) {
            auto** id = &s.identities[object.disk.identity % 64];
            while (*id != record)
                id = &(*id)->next;
            *id = record->next;
            record->key = node.identity;
            record->next = s.identities[node.identity % 64];
            s.identities[node.identity % 64] = record;
        }
        publish(object, node);
        object.next = s.buckets[node.identity % 64];
        s.buckets[node.identity % 64] = &object;
    }
    vfs::retain(destination);
    auto* previous = source.parent;
    source.parent = &destination;
    for (unsigned i = 0; (source.mutable_name[i] = name[i]); ++i) {
    }
    vfs::release(previous);
    ++s.revision;
    return 0;
}

long information(const vfs::Node& node, tunix_fs_info& out) {
    auto& s = state(node);
    Shared io(s);
    Lock index(s.mutex);
    if (!s.writable && !s.free_valid) {
        if (auto error = s.volume().free_clusters(s.readonly_free))
            return error;
        s.free_valid = true;
    }
    out.block_bytes = out.fragment_bytes = s.volume().cluster_bytes();
    out.blocks = s.volume().clusters();
    out.blocks_free = out.blocks_available =
        s.writable ? s.mutator.free_clusters() : s.readonly_free;
    // FAT has no fixed inode pool. UINT64_MAX explicitly means unavailable,
    // rather than inventing a zero-capacity pool or a Unix ownership model.
    out.inodes = out.inodes_free = out.inodes_available = UINT64_MAX;
    out.name_max = name_limit;
    out.flags = s.writable ? 0 : TU_FS_READONLY;
    __builtin_memcpy(out.type, "fat32", 6);
    return 0;
}

long can_unmount(const vfs::Node& node) {
    auto& s = state(node);
    if (!s.mutex.try_lock())
        return -TU_EBUSY;
    long error =
        __atomic_load_n(&s.mount.references, __ATOMIC_ACQUIRE) == s.count + 1 ? 0 : -TU_EBUSY;
    for (auto* bucket : s.buckets)
        for (auto* n = bucket; n; n = n->next) {
            unsigned owners = 1 + unsigned(s.mount.root->node == &n->node);
            for (auto* d = s.entries; d; d = d->next)
                owners += d->entry.node == &n->node;
            if (__atomic_load_n(&n->node.references, __ATOMIC_ACQUIRE) != owners)
                error = -TU_EBUSY;
        }
    s.mutex.unlock();
    return error;
}

long synchronize(const vfs::Node& node) {
    auto& s = state(node);
    Exclusive io(s);
    return s.writable ? s.mutator.sync() : 0;
}

const vfs::Mutations mutations{create, remove, nullptr, rename, nullptr};
const vfs::Filesystem operations{.name = "fat32",
                                 .lookup = lookup,
                                 .entry = enumerate,
                                 .mountable = true,
                                 .mountpoints = true,
                                 .metadata = metadata,
                                 .mutations = &mutations,
                                 .information = information,
                                 .sync_backing = synchronize,
                                 .can_unmount = can_unmount};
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
    s->mount.publication_changed = [](vfs::Mount& mount) {
        block::observation::mounted(mount.storage_observation,
                                    mount.published_views || mount.attached,
                                    mount.published_roots || (mount.attached && !mount.covered));
    };
    s->mount.filesystem = &operations;
    s->mount.device = vfs::new_filesystem_identity();
    if (!s->mount.device) {
        s->~State();
        memory::deallocate(s);
        return -TU_EOVERFLOW;
    }
    s->mount.destroy = [](vfs::Mount* mount) {
        auto* object = reinterpret_cast<State*>(mount);
        object->~State();
        memory::deallocate(object);
    };
    auto error = disk.slice(entry, s->view);
    if (!error)
        s->files.bind(s->view, s->mutations);
    if (!error)
        error = s->readonly_volume.open(s->view.reader());
    state_ = s; // Rollback and successful teardown use the same owner path.
    if (!error)
        error = make_path(*s, s->volume().root(), "", nullptr, root_);
    if (error) {
        reset();
        return error;
    }
    s->mount.root = root_.get();
    return 0;
}

long Filesystem::open_writable(const block::Device& device, unsigned number, const Policy& policy) {
    uint64_t wall;
    if (!clock::realtime(wall) || wall / 1000000000 > UINT32_MAX)
        return -TU_EOVERFLOW;
    if (state_)
        return -TU_EBUSY;
    auto* s = allocate<State>();
    if (!s)
        return -TU_ENOMEM;
    s->mount.attached = false;
    s->mount.publication_changed = [](vfs::Mount& mount) {
        block::observation::mounted(mount.storage_observation,
                                    mount.published_views || mount.attached,
                                    mount.published_roots || (mount.attached && !mount.covered));
    };
    s->policy = policy;
    s->mount.nosuid = true;
    s->mount.read_only = false;
    s->mount.filesystem = &operations;
    s->mount.device = vfs::new_filesystem_identity();
    if (!s->mount.device) {
        s->~State();
        memory::deallocate(s);
        return -TU_EOVERFLOW;
    }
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

    long error = s->writer.open_partition(device, number);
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
            *s->mutation_workspace);
    if (!error)
        s->writable = true;
    Entry root = s->volume().root();
    if (!error)
        error = make_path(*s, root, "", nullptr, root_);
    if (error) {
        reset();
        return error;
    }
    s->mount.root = root_.get();
    s->mount.storage_observation = s->writer.describe_filesystem(TU_FS_FAT32, s->mount.device);
    {
        Exclusive io(*s);
        s->power_ready = true;
    }
    return 0;
}

long Filesystem::open_readonly(const block::Device& device, unsigned number) {
    partition::ReadOnlyView view;
    if (auto error = view.open_partition(device, number))
        return error;
    partition::Entry entry{};
    entry.sectors = view.reader().sectors;
    const auto error = open(view, entry);
    if (!error)
        state_->mount.storage_observation =
            state_->view.describe_filesystem(TU_FS_FAT32, state_->mount.device);
    return error;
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
