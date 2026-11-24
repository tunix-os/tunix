#pragma once
#include <kernel/spinlock.hpp>
#include <kernel/vfs_path.hpp>
#include <kernel/vfs_image.hpp>
#include <kernel/wait.hpp>
#include <tunix/abi.h>
#include <tunix/fs_info.h>
#include <kernel/credentials.hpp>
#include <kernel/posix_acl.hpp>
#include <kernel/poll.hpp>

namespace kernel::ipc { struct EventDomain; }

namespace kernel::vfs {
struct Node;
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
    uint32_t atime = 0, mtime = 0;
};

/**
 * Caller holds the topology writer. Backends prepare all objects before disk
 * publication and atomically update cached ancestry/metadata on success.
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
 * Namespace operations may block and return backend errors. Future service
 * adapters can provide these operations without changing pathname semantics.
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
    /// Explicit backing synchronization; no topology or descriptor locks held.
    long (*sync_backing)(const Node&) = nullptr;
    /// Nonblocking final-attachment admission under ancestry exclusion. No IO,
    /// allocation or waits: EBUSY permits retry after orphan/VM retirement.
    long (*can_unmount)(const Node&) = nullptr;
    bool entry_identity = false; ///< Ordinary dirents report canonical backing inode and type.
};

/**
 * Backends see kernel staging buffers and a checked transfer adapter, never a
 * raw user address. Future RPC backends can replace operations behind a file.
 */
struct Transfer {
    void* context;
    bool (*out)(void*, size_t, const void*, size_t);
    bool (*in)(void*, size_t, void*, size_t);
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
    long (*truncate)(File&, uint64_t) = nullptr;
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
    /// Reserve storage and extend EOF if needed, preserving existing bytes and position.
    long (*allocate)(File&, uint64_t offset, uint64_t length) = nullptr;
    /// Append atomically at EOF without modifying the open description's cursor.
    long (*append_at_end)(File&, Transfer&, size_t) = nullptr;
};

struct File {
    unsigned references = 1;
    uint64_t slots = 0; ///< Descriptor and admitted-transfer owners; bit 63 closes admission.
    bool close_notified = false;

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

constexpr unsigned initial_descriptors = 32;
constexpr unsigned max_descriptors = TU_OPEN_MAX;

struct Descriptor {
    File* file = nullptr;
    uint64_t rights = 0;
    bool close_on_exec = false;
    bool reserved = false; ///< Unpublished multi-FD creation; excluded from fork.
};

struct Files {
    thread::Mutex enrollment_gate;
    ipc::EventDomain* event_domain = nullptr; ///< Lazily published under the enrollment gate.
    unsigned record_activity = 0; ///< Active record locks and waiters, published by their registry.
    unsigned service_bindings = 0; ///< Atomic hint; authority gate serializes actual bindings.
    unsigned references = 1;
    unsigned process_owners = 1; ///< Includes unpublished process creation reservations.
    SpinLock lock;               ///< Lookup/publication only; never held across backend calls.
    Descriptor initial[initial_descriptors]{};
    // Slot addresses stay stable through growth. The table lock protects both
    // the directory and slot contents; no slot reference escapes that lock.
    struct Segments {
        Descriptor* pages[max_descriptors / initial_descriptors]{};

        Descriptor& operator[](unsigned index) {
            return pages[index / initial_descriptors][index % initial_descriptors];
        }
    } entries{{initial}};
    unsigned capacity = initial_descriptors; ///< Grows under lock, never shrinks.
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
long executable_image(const Path&, Image&, const security::Credentials*);
long executable_image(const File&, Image&, const security::Credentials*);
long path(const Path& node, char* output, size_t capacity, MountNamespace* space = nullptr);
bool directory(const Node& node);
bool directory(const Dentry& entry);
long image(const Path& base, const char* path, Image&,
           const security::Credentials* credentials = nullptr, bool secure = false,
           MountNamespace* space = nullptr);
void stat(const Node& node, tunix_stat& output);
void stat(const Dentry& entry, tunix_stat& output);
long information(const Path&, tunix_fs_info&);

Files* create_files();
Files* copy_files(Files& source);
void retain(Files& files);
void release(Files* files);
bool attach_console(Files& files, MountNamespace* space = nullptr);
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
constexpr unsigned max_transfer_descriptors = 4;
long install_reference(Files& files, File& file, bool cloexec);
/** Borrow the immutable source only while retaining the owning File. */
const Image* file_image(const File&);
long pin_description(Files& files, int descriptor, uint64_t rights, Descriptor& result);
/** Admit a queued descriptor owner plus its file pin under the source table lock.
 * Unlike an in-flight I/O pin, this keeps close_last from running in transit.
 * Ownership moves with the attachment record; balance with drop_transfer. */
long get_transfer(Files& files, int descriptor, Descriptor& result);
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
    int slots[max_transfer_descriptors]{};
    unsigned count = 0;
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
long open(Files& files, const Path& base, const char* path, unsigned flags,
          const security::Credentials* credentials = nullptr, bool confined = false,
          unsigned mode = 0666, unsigned mask = 0022, bool secure = false,
          MountNamespace* space = nullptr);
long close(Files& files, int descriptor);
long duplicate(Files& files, int fd, int minimum, int target, bool cloexec,
               bool fcntl_minimum = false);
long fcntl(Files& files, int fd, int command, uint64_t value);
long read(File& file, Transfer& transfer, size_t bytes);
long write(File& file, Transfer& transfer, size_t bytes);
long ioctl(File& file, uint64_t command, Transfer& transfer, uint64_t value);
long seek(File& file, int64_t offset, int origin);
long advise(Files&, int fd, int64_t offset, int64_t length, unsigned hint);
long entries(File& file, Transfer& transfer, size_t bytes, MountNamespace* space = nullptr);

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
