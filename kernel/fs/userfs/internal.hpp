// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <kernel/cache_readahead.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/userfs.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/name_cache.hpp>
#include <kernel/metadata_cache.hpp>
#include <tunix/userfs.h>
#include <new>
#include "upstream/fuse_kernel.h"

namespace kernel::userfs {
// Linux FUSE 7.38 has the wire layouts we implement. Do not advertise later
// extensions simply because we update the vendored header or libfuse.
constexpr unsigned protocol_minor = 38;
constexpr size_t page = 4096;

template <class T> T* create(size_t charge_bytes = sizeof(T)) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               charge_bytes) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    if (!storage)
        return nullptr;
    auto* object = new (storage) T{};
    charge.commit();
    object->charge = static_cast<task_resource::Ticket&&>(charge);
    return object;
}

template <class T> void destroy(T* p) {
    if (p) {
        p->~T();
        memory::deallocate(p);
    }
}

struct Guard {
    thread::Mutex& lock;

    explicit Guard(thread::Mutex& m) : lock(m) {
        lock.lock();
    }

    Guard(const Guard&) = delete;

    ~Guard() {
        lock.unlock();
    }
};

struct Bytes {
    const void* data = nullptr;
    size_t size = 0;
    Bytes() = default;

    Bytes(const void* p, size_t length) : data(p), size(length) {}

    template <class T> explicit Bytes(const T& object) : data(&object), size(sizeof(T)) {}
};

inline Bytes string(const char* text) {
    size_t n = 1;
    while (text[n - 1])
        ++n;
    return Bytes(text, n);
}

inline bool contains(const char* text, size_t length, char c) {
    for (size_t i = 0; i < length; ++i)
        if (text[i] == c)
            return true;
    return false;
}

struct Payload {
    Bytes fixed{}, data{}, extra{};
};

struct Response {
    void* data = nullptr;
    size_t maximum = 0, minimum = 0;
    Response() = default;

    Response(void* p, size_t max, size_t min = 0) : data(p), maximum(max), minimum(min) {}

    template <class T> explicit Response(T& value) : Response(&value, sizeof(T), sizeof(T)) {}
};

struct Call;
struct Slot;

struct Name {
    vfs::Dentry entry{};
    ObjectNode index;
    task_resource::Ticket charge;
    Name *previous = nullptr, *next = nullptr;
    uint64_t until = 0;
    char text[TU_NAME_MAX + 1]{};
};

struct Inode {
    vfs::Node node{};
    ObjectNode index;
    task_resource::Ticket charge;
    uint64_t generation = 0, lookups = 0;
    thread::Mutex metadata;
    uint64_t revision = 1; ///< In-flight replies must precede no local edit or invalidation.
    bool editing = false;
    bool advise_plus = false; ///< A name lookup makes the next directory window want attributes.
    vfs::Dentry* directory = nullptr; ///< Weak, only while indexed under cache_lock.
    uint64_t changed = 0;             ///< Reject older observations after changes or newer replies.
    bool writing = false;
    unsigned direct = 0, cached = 0; ///< Incompatible aliases in writeback mode, under metadata.
    thread::WaitQueue writers;
    thread::WaitQueue edited;
    uint64_t until = 0;
    fuse_attr attributes{};
    char* target = nullptr; ///< Immutable after a symlink is published.
};

/** Serialize append, truncate and attribute publication across distinct open
 * descriptions. A reservation has no lock or VM lease during a daemon call. */
class Writer {
    Inode* owner = nullptr;

public:
    Writer() = default;
    Writer(const Writer&) = delete;
    long claim(Inode&);
    static long enter(Inode&);
    static void leave(Inode&);
    ~Writer();
};

struct Block;

/** Idle transfer memory is charged until reclaimed. Size classes span the
 * negotiated FUSE u16 page range. An empty bucket never limits concurrency. */
struct BufferPool {
    SpinLock lock;
    Block* spare[sizeof(uint16_t) * 8 + 1]{};
    void reclaim();

    ~BufferPool() {
        reclaim();
    }
};

struct Buffer {
    Block* block = nullptr;
    BufferPool* pool = nullptr;
    uint8_t* bytes = nullptr;
    size_t size = 0;
    Buffer() = default;
    Buffer(const Buffer&) = delete;
    bool allocate(size_t count, BufferPool* reuse = nullptr);
    ~Buffer();
};

struct Handle {
    task_resource::Ticket charge;
    uint64_t id = 0;
    unsigned flags = 0, open_flags = 0;
    uint64_t sync_cursor = 0; ///< Independent opens observe volume failures separately.
    SpinLock stream_lock;
    cache::Readahead stream; ///< Shared only by aliases of this open description.
    // Directory wire window. The VFS position reservation serializes readers.
    Buffer entries;
    size_t cursor = 0, end = 0;
    uint64_t next = 0;
    bool plus = false, plain = false, tracked = false;
};

inline Inode& inode(vfs::Node& n) {
    return reinterpret_cast<Inode&>(n);
}

inline Handle& handle(vfs::File& f) {
    return *static_cast<Handle*>(f.context);
}
struct Volume;

/** Kernel-owned pending list and issued ID index. Worker credits grow with
 * actual concurrency. The lock covers queue links and state, never page copies,
 * allocation, filesystem work or user faults. */
struct Channel {
    SpinLock lock;
    thread::WaitQueue events;
    ipc::PollSource poll;
    Call* first = nullptr;
    Call* last = nullptr;
    ObjectIndex issued;
    uint64_t serial = 1; // INIT owns unique 1.
    bool initializing = false, initialized = false;
    bool ready = false, stopped = false, dead = false;
    tunix_userfs_stats stats{};
    SpinLock slot_lock;
    ObjectIndex slots;
    unsigned negotiated = 0;
    unsigned max_read = 0, max_write = 0, max_readahead = 0;
};

struct Volume {
    vfs::Mount mount{}; // Owning allocation, reclaimed after the final inode and provider.
    task_resource::Ticket charge;
    tunix_userfs_options options{};
    uint32_t uid = 0, gid = 0;
    uint64_t namespace_id = 0;
    Channel channel;
    BufferPool buffers;
    thread::Mutex lifecycle;
    uint64_t provider = 0, image = 0;
    Volume *previous = nullptr, *next = nullptr;
    user::Process* owner = nullptr; // Weak, registry lock.
    bool detached = false;

    // Protected by cache_lock. The inode index is weak. Positive entries pin
    // both inode and parent, negative entries pin only the parent.
    SpinLock cache_lock;
    vfs::NameCache<Name> names;
    ObjectIndex inodes;
    // Dirty pages share one device budget even across many small files.
    cache::Object budget{cache::Kind::data, true, this, nullptr, nullptr, nullptr, nullptr};
    struct Pages* dirty = nullptr; ///< Open-handle pins, released at completion or abort.
    struct Pages* dirty_tail = nullptr;
    uint64_t sync_cursor = 0; ///< Whole-namespace sync never consumes a descriptor's errors.
    uint64_t dirty_epoch = 0; ///< High-water mark for syncfs, skips later arrivals.
    vfs::MetadataShrinker shrinker;
    Name *oldest_name = nullptr, *entries = nullptr;
    size_t entry_count = 0;
    vfs::Dentry* moving = nullptr; ///< Directory moves only, under VFS writer.
    bool retired = false;
};

inline Volume& volume(vfs::Mount& mount) {
    return *reinterpret_cast<Volume*>(&mount);
}

inline Volume& volume(const vfs::Node& node) {
    return volume(*node.mount);
}

inline bool disconnected(const Volume& v) {
    return __atomic_load_n(&v.channel.dead, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&v.detached, __ATOMIC_ACQUIRE);
}

/// A successful response is the validated payload length, excluding the header.
/// Input and output storage belong to the blocked kernel caller until return.
long request(Volume&, unsigned opcode, uint64_t node, Payload = {}, Response = {},
             const security::Credentials* = nullptr);
/// Queue a no-reply reference retirement without blocking a path destructor.
void forget(Volume&, uint64_t node, uint64_t references);
/// Final close cannot wait for an arbitrary daemon. FLUSH reports errors earlier.
void release_handle(Volume&, uint64_t node, bool directory, const fuse_release_in&);
long exchange(Volume&, user::Process&, unsigned operation, uintptr_t, size_t);
bool serving(Volume&);
/// Signals wake the exact queue currently registered for this thread.
thread::WaitResult wait_event(thread::WaitQueue&, thread::WaitQueue::Predicate, void*);
void stop(Channel&);
void disconnect(Volume&);
void destroy_slots(Volume&);
void publication_changed(vfs::Mount&);
/// On success exactly one completion owns the snapshot, including disconnect.
/// Submission failure never transfers ownership.
long submit_write(Volume&, uint64_t node, Payload, Response, void*, void (*)(void*, long));
void abort_writes(Volume&);
long notification(Volume&, int code, const void* payload, size_t length);
long make_root(Volume&, vfs::Path&);
void retire_cache(Volume&);
bool allowed(const Volume&, const security::Credentials&);
long update(Inode&, const fuse_attr&, uint64_t seconds, uint32_t nanos, uint64_t observed = 0);
long cache_entry(const vfs::Path&, const char*, const fuse_entry_out&, uint64_t revision,
                 vfs::Path* output = nullptr, uint64_t observed = 0);
void expire(Inode&);
/// Recheck an expired cached file through its handle, outside all cache gates.
long refresh_data(vfs::File&);
/// A failed or interrupted mutation may already have reached its provider.
void uncertain(Inode&);
/// Change a cached name after provider success. Caller holds topology writer.
void remove_name(const vfs::Path&, const char*, const vfs::Path* replacement = nullptr);
long change(vfs::Walk&, const vfs::Change&, const security::Credentials&);
long attributes(vfs::Node&, const vfs::Attributes&);
long xattr(vfs::Node&, const security::Credentials&, const vfs::UserAttribute&);
long enumerate(vfs::File&, int64_t, tunix_dirent*, size_t);
long information(const vfs::Node&, tunix_fs_info&);
long synchronize(const vfs::Node&, vfs::File*);
extern const vfs::Filesystem filesystem;
extern const vfs::Operations operations;
}
