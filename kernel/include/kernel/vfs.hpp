// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/spinlock.hpp>
#include <kernel/vfs_path.hpp>
#include <kernel/vfs_image.hpp>
#include <kernel/wait.hpp>
#include <tunix/abi.h>
#include <tunix/fs_info.h>
#include <tunix/file_range.h>
#include <kernel/credentials.hpp>
#include <kernel/posix_acl.hpp>
#include <kernel/poll.hpp>
#include <kernel/object_index.hpp>
#include <kernel/fd_table.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::user {
struct SharedObject;
}

namespace kernel::ipc {
struct EventDomain;
}

namespace kernel::vfs {
struct Node;
struct RecordRange;
struct UserAttribute;
struct FileExtents;
struct RecordWaiter;
struct MountNamespace;
struct Dentry;
/** Full inode synchronization or data-integrity metadata only. Backends may
 * persist extra packed fields; neither mode omits allocation/size dependencies. */
enum class SyncIntent { full, data };
struct File;

struct Attributes {
    enum : unsigned {
        mode_bit = 1,
        owner_bit = 2,
        times_bit = 4,
        atime_omit = 8,
        mtime_omit = 16,
        times_now = 32
    };

    unsigned fields = 0;
    uint32_t mode = 0, uid = UINT32_MAX, gid = UINT32_MAX;
    tunix_timespec atime{}, mtime{}; ///< Backend checks its own epoch and precision.
};

/**
 * Local backends hold the topology writer through publication. A deferred
 * backend uses Deferred::change for names and runs attributes on a pinned
 * inode outside the topology lease. See Walk for the reservation rules.
 */
struct Mutations {
    long (*create)(Dentry&, const char*, uint32_t mode, uint32_t uid, uint32_t gid, unsigned mask,
                   const char* symlink, Path&);
    long (*remove)(Dentry&, Dentry&, bool directory);
    long (*link)(Dentry&, const char*, Node&, Path&);
    long (*rename)(Dentry&, Dentry&, const char*, Dentry* replacement);
    long (*attributes)(Node&, const Attributes&);
};

/**
 * Namespace operations may block and return backend errors. Use deferred
 * hooks for providers that must drop the topology lease before blocking.
 */
struct Filesystem {
    const char* name;
    long (*lookup)(Dentry&, const char*, Path&);
    /// Copy name, inode and next cookie under the backend directory lock.
    long (*entry)(File&, int64_t, tunix_dirent&);
    bool mountable = false;   ///< Explicit kernel backend publication, never user authority.
    bool mountpoints = false; ///< Stable dentry identity required for cover edges.
    // Published authorization/stat state must be coherent and cached. These
    // callbacks cannot perform I/O or allocate; null retains the mode-only path.
    bool (*authorize)(const Node&, const security::Credentials&, unsigned) = nullptr;
    void (*metadata)(const Node&, tunix_stat&) = nullptr;
    /// May block under the resolver's topology read lease. Return the exact
    /// target length (without NUL) or a negative errno; never truncate.
    long (*readlink)(const Node&, char*, size_t) = nullptr;
    /// Zero on a complete read, negative errno on failure.
    /// Explicit executable-image admission. Metadata and bytes stay immutable
    /// while the owning Path is pinned. Writable backends need an execution lease
    /// before implementing this contract; ordinary read() alone is insufficient.
    long (*image_read)(const Node&, uint64_t, void*, size_t) = nullptr;
    /// Mutable sources atomically authorize/capture metadata and exclude writable
    /// open descriptions. Final end runs on the image reclaimer before Path release.
    long (*image_begin)(const Node&, const security::Credentials*, unsigned,
                        ImageMetadata&) = nullptr;
    void (*image_end)(const Node&) = nullptr;
    const Mutations* mutations = nullptr;
    long (*acl)(Node&, bool defaults, security::PosixAcl&, bool set, bool clear_setgid) = nullptr;
    /** Allocation snapshot with backing/lifecycle admission owned by the backend.
     * May sleep; no descriptor/namespace locks are held. Missing means ENOTSUP.
     * VFS adds the selected attachment's restrictions after the callback. */
    long (*information)(const Node&, tunix_fs_info&) = nullptr;
    /// Sync the backing with no topology or descriptor locks held. The optional
    /// open description carries the caller's error cursor for syncfs(2).
    long (*sync_backing)(const Node&, File*) = nullptr;
    /// Nonblocking final-attachment admission under ancestry exclusion. No IO,
    /// allocation or waits: EBUSY permits retry after orphan/VM retirement.
    long (*can_unmount)(const Node&) = nullptr;
    bool entry_identity = false; ///< Ordinary dirents report canonical backing inode and type.
    /// Operate on a pinned path after descriptor and topology release. Authorize
    /// the caller against the inode under the same admission as the operation.
    /// Returns a byte count for queries, zero on mutation, or a negative errno.
    long (*xattr)(Node&, const security::Credentials&, const UserAttribute&) = nullptr;
    /// GETFLAGS, SETFLAGS or GETVERSION with a kernel-owned word. May sleep.
    /// The caller has pinned the path and checked descriptor and mount rights.
    long (*file_attributes)(Node&, const security::Credentials&, unsigned long command,
                            uint32_t& word) = nullptr;
    /** Optional sequential enumeration under the same topology lease as entry().
     * Fill up to capacity zeroed kernel records, returning the complete prefix
     * (in records), zero at EOF, or a negative errno before the first record.
     * Release backend locks before return. Only VFS commits the shared offset
     * after checked copies. Neither the array nor any cursor survives a call. */
    long (*entry_batch)(File&, int64_t cookie, tunix_dirent*, size_t capacity) = nullptr;
    /// Optional refreshable namespace. Lookup and stat are cache-only under topology.
    const struct Deferred* deferred = nullptr;
};

/// Submission-time file size ceiling, checked under the backend write reservation.
struct FileSizeLimit {
    uint64_t ceiling = UINT64_MAX;
    bool exceeded = false; ///< The caller posts SIGXFSZ after backend locks are released.

    bool allow_growth(uint64_t previous, uint64_t next) {
        exceeded = next > ceiling && next > previous;
        return !exceeded;
    }

    bool limit_write(uint64_t offset, size_t& bytes) {
        if (!bytes || ceiling == UINT64_MAX)
            return true;
        if (offset >= ceiling) {
            exceeded = true;
            return false;
        }
        if (bytes > ceiling - offset)
            bytes = size_t(ceiling - offset);
        return true;
    }
};

/** One window of leased cache pages, in ascending file order. The first
 * page starts at within, the following pages at zero. A null prepare copies
 * out to the user. For a write, preflight ALL user aliases, call prepare
 * once, then copy in without faults or failure. No pointer escapes the call.
 * A refusal before publication may request staged I/O with EAGAIN. */
struct ResidentIo {
    uint8_t* const* pages;
    unsigned within;
    size_t bytes;
    void* context;
    long (*prepare)(void*);
};

/// Checked transfer adapter between backend staging buffers and caller storage.
struct Transfer {
    void* context;
    bool (*out)(void*, size_t, const void*, size_t);
    bool (*in)(void*, size_t, void*, size_t);
    FileSizeLimit file_size{};
    /// Optional no-fault transfer. Never wait for a VM lock or attempt a fault
    /// while the caller owns cache contents. The offset is in the user buffer.
    long (*resident)(void*, size_t, const ResidentIo&) = nullptr;
};

struct Operations {
    long (*read)(File&, Transfer&, size_t);
    long (*write)(File&, Transfer&, size_t);
    long (*ioctl)(File&, uint64_t, Transfer&, uint64_t);
    void (*release)(File&);
    unsigned (*ready)(File&) = nullptr;
    ipc::PollSource* (*source)(File&) = nullptr;
    /// Overrides node metadata for per-open snapshots; also supplies anonymous metadata.
    /// Must not block or mutate the file position.
    void (*stat)(File&, tunix_stat&) = nullptr;
    bool write_empty = false;  ///< Message sockets may enqueue an empty record.
    bool transferable = false; ///< Anonymous leaf objects only; no outgoing file references.
    // Nonblocking callback after table/transport unlock. Final FD/transfer removal sets
    // File::slots' closing bit before unlocking; operation pins cannot reopen it.
    void (*close_last)(File&) = nullptr;
    bool mandatory_cloexec = false;
    long (*open)(File&, unsigned) = nullptr;
    long (*truncate)(File&, uint64_t, FileSizeLimit&) = nullptr;
    /// Data intent may persist extra packed metadata; it must include size/allocation.
    long (*sync)(File&, SyncIntent) = nullptr;
    long (*read_at)(File&, Transfer&, size_t, uint64_t) = nullptr;
    long (*write_at)(File&, Transfer&, size_t, uint64_t) = nullptr;
    /// Nonfailing post-publication notification, outside namespace/table locks.
    /// Unlike open(), this never runs for a descriptor installation rollback.
    void (*opened)(File&, unsigned) = nullptr;
    /// Fallible preparation after pathname authorization/topology unlock, before
    /// descriptor publication. The owning Path pins the resolved object across
    /// rename/detach. Service backends may wait here without namespace/table locks;
    /// release() must reclaim partial state on any failure. Unlike opened(), this
    /// runs before the descriptor is visible and cannot report success early.
    long (*open_unlocked)(File&, unsigned, const security::Credentials&) = nullptr;
    /// Anonymous byte objects explicitly opt into cursor seeking. This does not
    /// create pathname, image, mmap or directory authority for the descriptor.
    bool seekable = false;
    /// Best-effort byte-range prefetch; caller holds a read-authorized file pin.
    void (*prefetch)(File&, uint64_t offset, uint64_t length) = nullptr;
    /// Allocate, zero or punch a byte range without moving the descriptor.
    /// Mode zero reserves storage and extends EOF, preserving existing bytes.
    long (*allocate)(File&, uint64_t offset, uint64_t length, FileSizeLimit&,
                     unsigned mode) = nullptr;
    /// Append atomically at EOF without modifying the open description's cursor.
    long (*append_at_end)(File&, Transfer&, size_t) = nullptr;
    /// First byte of data or hole at/after offset. Under position reservation
    /// in thread context. Return ENXIO beyond EOF or when no data remains.
    /// Omit for a dense view ending in a single implicit hole at EOF.
    long (*seek_range)(File&, uint64_t offset, bool data) = nullptr;
    /// Snapshot one bounded run of file mappings. No user memory accesses.
    /// Success advances the cursor or completes it. Negative errno on failure.
    long (*extents)(File&, FileExtents&) = nullptr;
    /// Per-descriptor close, after withdrawal. Can fail without resurrecting the slot.
    long (*flush)(File&) = nullptr;
    bool read_empty = false; ///< Fixed-record descriptors may reject short reads, including zero.
    /// Storage shared by byte I/O and file mappings on volatile files.
    /// The caller pins this file and applies ordinary file and mount rights.
    user::SharedObject& (*pages)(File&) = nullptr;
};

struct File {
    unsigned references = 1;
    uint64_t slots = 0; ///< Descriptor and admitted-transfer owners; bit 63 closes admission.
    bool close_notified = false;
    bool notify_close = false;        ///< Pair a published OPEN with one final CLOSE.
    bool flock_participating = false; ///< Atomic sticky last-slot notification request.
    bool flock_attached = false;      ///< Retains inode lock state until the final slot closes.
    /// Set before publication for append-only write descriptions. VMA
    /// references retain the description (and writer lease) across close.
    bool append_only = false;
    bool direct_io = false;     ///< Handle bypasses cached data and cannot establish a file VMA.
    uint8_t flock_mode = 0;     ///< Protected by the inode's flock shard.
    unsigned flock_waiters = 0; ///< Conflict callers that may still be parked on this description.

    bool closing() const {
        return __atomic_load_n(&slots, __ATOMIC_ACQUIRE) >> 63;
    }

    Node* node = nullptr;
    Path entry;
    const Operations* operations = nullptr;
    thread::Mutex position_lock;
    thread::WaitQueue position_changed;
    bool position_busy = false;
    thread::Mutex flags_lock; ///< Serializes flag changes with checked attribute snapshots.

    union {
        uint64_t writeback_error_seen = 0; ///< Regular file writeback error cursor.
        uint64_t fifo_writer_epoch;        ///< Named reader's initial writer epoch for POLLHUP.
    }; ///< Shared by dup/fork aliases of this description.

    int64_t position = 0;
    uint32_t flags = 0;
    uint32_t read_advice = TU_FADV_NORMAL; ///< Relaxed access-pattern hint shared by dup/fork.
    void* context = nullptr;
};

using DescriptorTree = DescriptorBranch<DescriptorBranch<DescriptorBranch<DescriptorLeaf>>>;
constexpr unsigned initial_descriptors = DescriptorLeaf::span;
constexpr unsigned max_descriptors = DescriptorTree::span;

struct Files {
    thread::Mutex enrollment_gate;
    ipc::EventDomain* event_domain = nullptr; ///< Lazily published under the enrollment gate.
    size_t record_activity = 0; ///< Active record locks and waiters, published by their registry.
    RecordRange* record_ranges =
        nullptr; ///< Descriptor-table membership under the record-lock gate.
    RecordWaiter* record_waiters = nullptr; ///< Blocked requests under the record-lock gate.
    // Direct render wakeups only search the caller's table. These roots
    // own no storage in an idle process. The queue lock protects short
    // index operations only, independent of descriptor setup and teardown.
    SpinLock render_queue_lock;
    ObjectIndex render_identities, render_descriptors;
    unsigned service_bindings = 0; ///< Atomic hint; authority gate serializes actual bindings.
    unsigned references = 1;
    unsigned process_owners = 1; ///< Includes unpublished process creation reservations.
    SpinLock lock;               ///< Lookup/publication only; never held across backend calls.
    // Ordinary processes never need to allocate a branch for stdio and small FD sets.
    DescriptorLeaf initial;
    DescriptorTree overflow;

    /// Nullable storage lookup. A reserved slot has no published File.
    Descriptor* slot(unsigned index) {
        if (index < initial_descriptors)
            return initial.slot(index);
        return index < max_descriptors ? overflow.slot(index) : nullptr;
    }

    Descriptor* lookup(unsigned index) {
        auto* entry = slot(index);
        return entry && entry->file ? entry : nullptr;
    }

    void set(unsigned index, Descriptor entry) {
        if (index < initial_descriptors)
            initial.set(index, entry);
        else
            overflow.set(index, entry);
    }

    /// Returns max_descriptors when there is no match.
    unsigned find(unsigned first, bool occupied) const {
        if (first < initial_descriptors) {
            const unsigned match = initial.find(first, occupied);
            if (match < initial_descriptors)
                return match;
            first = initial_descriptors;
        }
        return first < max_descriptors ? overflow.find(first, occupied) : max_descriptors;
    }
};

/**
 * Every successful lookup returns an owning path. Backends must pin results
 * while holding their directory lock; callers never receive an unowned lookup.
 */
bool initialize();
#if TUNIX_SELF_TESTS
void namespace_self_test();
#endif
Path root();
long resolve(const Path& base, const char* path, Path& result,
             const security::Credentials* credentials = nullptr, bool confined = false,
             bool follow_final = true, MountNamespace* space = nullptr);
bool permitted(const Node& node, const security::Credentials& credentials, unsigned access);
/// Snapshot an already resolved executable under its retained attachment policy.
long trusted_snapshot(const Path&, MountNamespace*, const char* name, Image&, bool executable);
long executable_image(const Path&, Image&, const security::Credentials*);
long executable_image(const File&, Image&, const security::Credentials*);
long path(const Path& node, char* output, size_t capacity, MountNamespace* space = nullptr);
bool directory(const Node& node);
bool directory(const Dentry& entry);
long image(const Path& base, const char* path, Image&,
           const security::Credentials* credentials = nullptr, bool secure = false,
           MountNamespace* space = nullptr, Path* resolved = nullptr);
void stat(const Node& node, tunix_stat& output);
void stat(const Dentry& entry, tunix_stat& output);
long information(const Path&, tunix_fs_info&);

Files* create_files();
Files* copy_files(Files& source);
void retain(Files& files);
void release(Files* files);
bool attach_console(Files& files, MountNamespace* space = nullptr);
/// Requires an unpublished table or a single-task exec after unsharing CLONE_FILES.
void close_exec(Files& files);
/**
 * Check authority and pin in the same table transaction. A successful pin
 * admits the operation even if the slot is subsequently closed or restricted.
 */
long get(Files& files, int descriptor, uint64_t required, File*& result);
/**
 * Adds table references only after successful checked pair copyout. The caller
 * retains its original file references on both success and failure.
 */
long install_pair(Files& files, File& first, File& second, bool cloexec, Transfer& transfer);
long install_reference(Files& files, File& file, bool cloexec, uint64_t rights = TU_RIGHT_ALL);
/** Borrow the immutable source only while retaining the owning File. */
const Image* file_image(const File&);
/// Borrow the original source identity through an independent image view.
const File& image_origin(const File&);
/// Open a read-only worker image with an independent cursor. The descriptor
/// must pin a source and authorize all requested rights. Returns FD or -errno.
long reopen_image(Files&, const Descriptor&, uint64_t rights);
/// Install a pinned image in a private launch table. The caller checks permissions.
/// Returns a read-only script FD, an execute-only monitor FD, or negative errno.
long install_launch_image(Files&, const Path&, const Image&, bool execute);
/// True only for an execute-only image prepared by a secure account switch.
bool launch_executable(const File&);
/// Identify permitted VFS byte streams. IPC validates pipes and relay sockets separately.
bool account_stdio(const File&);
long pin_description(Files& files, int descriptor, uint64_t rights, Descriptor& result);
/** Admit a queued descriptor owner plus its file pin under the source table lock.
 * Unlike an in-flight I/O pin, this keeps close_last from running in transit.
 * Ownership moves with the attachment record. Balance with drop_transfer.
 * A pair channel must reserve a cycle-free graph edge before publication. */
long get_transfer(Files& files, int descriptor, Descriptor& result, const File* channel = nullptr);
/// Copy a reviewed subset of one source slot into an unpublished, private table.
/// Preparation may allocate. Rollback is ordinary destruction of the private table.
long delegate_worker(Files& parent, int source, Files& child, int target, uint64_t rights);
void drop_transfer(Descriptor&); ///< Outside transport/table locks; may trigger final close.
/**
 * May install fewer than requested at the FD ceiling. Callback copies all user
 * results before publication; false rolls reservations back without consuming refs.
 */
long install_received(Files& files, const Descriptor* descriptions, unsigned count, bool cloexec,
                      bool (*copyout)(void*, const int*, unsigned), void* context);

/**
 * Exact-count reserved publication for authority transactions. reserve may allocate;
 * commit/cancel only take the table lock and may run under an owner state lock.
 */
struct Reservation {
    Reservation() = default;
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;

    unsigned count = 0;

    int* slots() {
        return overflow_.data ? overflow_.data : inline_;
    }

    /// Allocate outside the FD-table lock. Common small transactions use inline slots.
    bool prepare(unsigned requested) {
        return requested <= sizeof(inline_) / sizeof(*inline_) || overflow_.ensure(requested);
    }

private:
    int inline_[4]{};
    OwnedArray<int> overflow_;
};

long reserve_descriptors(Files&, unsigned count, Reservation&);
bool commit_descriptors(Files&, Reservation&, const Descriptor*, const File* admission = nullptr);
void cancel_descriptors(Files&, Reservation&);
unsigned ready(File& file);
void stat(File& file, tunix_stat& output);
bool terminal_file(const File&);
long rights_get(Files& files, int descriptor, uint64_t& result);
long rights_limit(Files& files, int descriptor, uint64_t rights);
void put(File* file);
/// Take another reference to an already pinned description. This neither
/// grants descriptor rights nor keeps a last-slot notification from firing.
void retain_file(File&);
long open(Files& files, const Path& base, const char* path, unsigned flags,
          const security::Credentials* credentials = nullptr, bool confined = false,
          unsigned mode = 0666, unsigned mask = 0022, bool secure = false,
          MountNamespace* space = nullptr, uint64_t inherited = TU_RIGHT_ALL,
          bool sink_only = false);
long close(Files& files, int descriptor);
/// Ignore vacant slots and close each live descriptor in the inclusive range.
void close_range(Files&, unsigned first, unsigned last);
/// Set FD_CLOEXEC on open slots in the inclusive range. Does not close,
/// withdraw bindings or change a different alias of an open description.
void cloexec_range(Files&, unsigned first, unsigned last);
long duplicate(Files& files, int fd, int minimum, int target, bool cloexec,
               bool fcntl_minimum = false);
/// Change only O_NONBLOCK, atomically with respect to F_SETFL on an alias.
long set_nonblocking(Files&, int fd, bool enabled);
long fcntl(Files& files, int fd, int command, uint64_t value);
long read(File& file, Transfer& transfer, size_t bytes);
long write(File& file, Transfer& transfer, size_t bytes);
long ioctl(File& file, uint64_t command, Transfer& transfer, uint64_t value);
long seek(File& file, int64_t offset, int origin);
long advise(Files&, int fd, int64_t offset, int64_t length, unsigned hint);
/// A foreign ABI can pack a different wire record. Return the number of bytes
/// committed or a negative errno. The file cursor advances only on success.
using EntryWriter = long (*)(Transfer&, size_t offset, size_t remaining, const tunix_dirent&);
long entries(File& file, Transfer& transfer, size_t bytes, MountNamespace* space = nullptr,
             EntryWriter encode = nullptr);

/**
 * Serialize offsets across I/O without holding a mutex across backend waits or
 * user copies. Caller pins the File and balances every successful reservation.
 */
bool position_begin(File&, int64_t&);
void position_end(File&, int64_t);

/**
 * A short process-context mutex acquisition may yield, but must observe pending
 * signals/termination. Stream operations never retain this guard while waiting.
 */
bool lock(thread::Mutex& mutex);
}
