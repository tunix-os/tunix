#include <kernel/ipc.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/metadata_cache.hpp>
#include <kernel/name_cache.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/buffered_io.hpp>
#include <tunix/hardware_info.h>
#include <kernel/ext2_vfs.hpp>
#include <kernel/ext2.hpp>
#include <kernel/ext2_mutation.hpp>
#include <kernel/ext2_concurrency.hpp>
#include <kernel/tuning.hpp>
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
    thread::Mutex writes;  ///< Whole-call append reservation; read faults never acquire it.
    thread::InodeRwLock access; ///< Inode data/layout admission; released before user copies.
    unsigned writers = 0, images = 0;
    unsigned cache_owners = 0; ///< Scratch for the indexed unmount census.
    ObjectNode index;
    CachedInode* next = nullptr;
    CachedInode** previous_link = nullptr;
};

struct Dentry {
    vfs::Dentry entry{};
    ObjectNode index;
    char name[256]{};
    Dentry* next = nullptr;
    Dentry* previous = nullptr;
    unsigned cache_owners = 0;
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
    thread::RwLock io;       ///< Lifecycle reader for sessions, writer for structural edits.
    thread::Mutex mutations; ///< Legacy domain reservation; acquired after lifecycle exclusion.
    file_pages::Domain files;
    thread::Mutex* groups = nullptr; ///< One lease per writable block group.
    thread::Mutex accounting;
    uint32_t free_blocks = 0, free_inodes = 0, reserved_blocks = 0;
    bool counts_valid = false; // Lifecycle exclusion protects invalidation.
    unsigned sessions = 0;
    thread::WaitQueue session_wait;
    bool writable = false;
    power::Storage power_storage{this};
    bool power_ready = false;
    file_pages::WriteBatch replacement;     ///< Exclusive legacy mutation preparation.
    file_pages::Source* tracking = nullptr; ///< Exclusive legacy-operation dependency owner.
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
        memory::deallocate(groups);
    }

    thread::Mutex mutex;
    vfs::InodeCache<CachedInode> inodes;
    unsigned entry_count = 0;
    vfs::NameCache<Dentry> names;
    Dentry* entries = nullptr;
    Dentry* oldest_name = nullptr;
    vfs::MetadataShrinker shrinker;
    bool closing = false;
};

namespace {
// Open/exec admission inspects inode metadata under the inode mutex. Only
// operations touching the shared page/layout indexes also need the domain.
struct LifecycleReader {
    thread::RwLock& lock;
    unsigned token;

    explicit LifecycleReader(State& s) : lock(s.io) {
        if (!lock.lock_shared(token))
            debug::panic("ext2", "invalid read context");
    }

    ~LifecycleReader() {
        lock.unlock_shared(token);
    }
};

struct Shared : LifecycleReader {
    State& state;

    explicit Shared(State& s) : LifecycleReader(s), state(s) {
        state.files.lock();
    }

    ~Shared() {
        state.files.unlock();
    }
};

// Structural edits exclude active sessions before entering the cache domain.
// Regular writes reserve their inode separately and release lifecycle/data
// leases around user copies, including faults back into this filesystem.
struct Exclusive {
    State& state;
    bool reserve;

    explicit Exclusive(State& s, bool reservation = true) : state(s), reserve(reservation) {
        if (!state.io.lock())
            debug::panic("ext2", "invalid mutation context");
        if (reserve && !state.mutations.lock())
            debug::panic("ext2", "invalid mutation reservation");
        state.files.lock();
        if (state.files.revoke_writers())
            debug::panic("file-cache", "writer revocation failed");
    }

    ~Exclusive() {
        state.counts_valid = false;
        state.files.unlock();
        if (reserve)
            state.mutations.unlock();
        state.io.unlock();
    }
};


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

template <class T, class... Args> T* allocate(Args&&... args) {
    auto* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{static_cast<Args&&>(args)...} : nullptr;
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
    bool changed = node.disk.size != disk.size || node.disk.sectors != disk.sectors;
    for (unsigned i = 0; i < 15; ++i)
        changed |= node.disk.blocks[i] != disk.blocks[i];
    if (changed)
        node.pages.invalidate_layout();
    node.disk = disk;
    node.pages.size = disk.size;
}

long enter_data(void* context, bool writer, uint64_t& token) {
    auto& node = *static_cast<CachedInode*>(context);
    auto& s = state(node.node);
    if (writer && !node.writes.lock())
        return -TU_EINTR;
    unsigned filesystem_token = 0;
    if (writer ? !s.io.lock() : !s.io.lock_shared(filesystem_token)) {
        if (writer)
            node.writes.unlock();
        return -TU_EINTR;
    }
    unsigned inode_token = 0;
    if (writer ? !node.access.lock() : !node.access.lock_shared(inode_token)) {
        if (writer) {
            s.io.unlock();
            node.writes.unlock();
        } else
            s.io.unlock_shared(filesystem_token);
        return -TU_EINTR;
    }
    token = (uint64_t(inode_token) << 32) | filesystem_token; // Both reader tokens survive CPU migration.
    return 0;
}

long try_enter_read(void* context, uint64_t& token) {
    auto& node = *static_cast<CachedInode*>(context);
    auto& s = state(node.node);
    unsigned filesystem_token;
    if (!s.io.try_lock_shared(filesystem_token))
        return -TU_EAGAIN;
    unsigned inode_token;
    if (!node.access.try_lock_shared(inode_token)) {
        s.io.unlock_shared(filesystem_token);
        return -TU_EAGAIN;
    }
    token = (uint64_t(inode_token) << 32) | filesystem_token;
    return 0;
}

void leave_data(void* context, bool writer, uint64_t token) {
    auto& node = *static_cast<CachedInode*>(context);
    auto& s = state(node.node);
    if (writer) {
        node.access.unlock();
        s.counts_valid = false;
        s.io.unlock();
        node.writes.unlock();
    } else {
        node.access.unlock_shared(unsigned(token >> 32));
        s.io.unlock_shared(uint32_t(token));
    }
}

struct DataRead {
    CachedInode& node;
    uint64_t token;

    explicit DataRead(const vfs::Node& n) : node(cached(n)) {
        if (enter_data(&node, false, token))
            debug::panic("ext2", "invalid inode read");
        state(node.node).files.lock();
    }

    ~DataRead() {
        state(node.node).files.unlock();
        leave_data(&node, false, token);
    }
};

long image_begin(const vfs::Node& node, const security::Credentials* authority, unsigned access,
                 vfs::ImageMetadata& output) {
    auto& s = state(node);
    LifecycleReader io(s);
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
    file.writeback_error_seen = state(*file.node).files.backing()->errors.sample();
    if ((flags & TU_O_ACCMODE) == TU_O_RDONLY)
        return 0;
    auto& s = state(*file.node);
    LifecycleReader io(s);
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

// Used only with exclusive lifecycle/domain admission; concurrent sessions carry
// their owner explicitly and cannot overlap this legacy mutation workspace.
struct DependencyOwner {
    State& state;

    DependencyOwner(State& s, file_pages::Source& source) : state(s) {
        if (state.tracking)
            debug::panic("ext2", "nested dependency owner");
        state.tracking = &source;
    }

    ~DependencyOwner() {
        state.tracking = nullptr;
    }
};

long sync_file_impl(vfs::File& file, vfs::SyncIntent intent) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::ext2_sync, 0);
    auto& s = state(*file.node);
    Exclusive guard(s);
    auto& node = cached(*file.node);
    if ((node.disk.mode & TU_S_IFMT) != TU_S_IFREG)
        return s.mutator.sync();
    uint64_t offset;
    size_t bytes;
    if (auto error = s.volume().inode_storage(node.disk.number, offset, bytes))
        return error;
    // The source retains allocation/inode dependencies across completion and
    // reclaim. Untracked structural edits require conservative mount closure.
    return node.pages.sync(offset, bytes, intent);
}

long sync_file(vfs::File& file, vfs::SyncIntent intent) {
    const auto result = sync_file_impl(file, intent);
    const auto observed =
        state(*file.node).files.backing()->errors.observe(file.writeback_error_seen);
    return result ? result : observed; // Observation never repairs a poisoned backend.
}

long truncate_file(vfs::File& file, uint64_t size, vfs::FileSizeLimit& limit) {
    auto& s = state(*file.node);
    auto& node = cached(*file.node);
    Lock writer(node.writes);
    Exclusive guard(s);
    {
        Lock metadata(node.metadata);
        if (node.images)
            return -TU_ETXTBSY;
    }
    if (!limit.allow_growth(node.disk.size, size))
        return -TU_EFBIG;
    // The surviving boundary frame receives a transactional replacement of its
    // bytes and sector ownership. Only pages entirely beyond EOF retire.
    bool resident_boundary;
    if (auto error = node.pages.prepare_truncate(size, resident_boundary))
        return error;
    DependencyOwner tracking(s, node.pages);
    Inode changed = node.disk;
    const auto error = s.mutator.truncate(changed, size, timestamp(),
                                          unsigned(tuning::get(tuning::ext2_reclaim_blocks)),
                                          resident_boundary);
    // A large shrink may finish several valid edits before an I/O error.
    publish(node, changed);
    if (auto revoke = user::revoke_file(node.pages, changed.size, 0, user::FileRevoke::truncate))
        return revoke;
    return error;
}

// Shared range preparation preserves unaffected canonical pages for both disk formats.
long prepare_write(CachedInode& node, uint64_t offset, size_t bytes) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::ext2_prepare, bytes);
    return node.pages.prepare_write(offset, bytes, file_pages::WritePolicy::replace_in_place);
}

// A session owns all staging and ordered group leases. Its transport takes the
// cache domain only for coherent reads/publication/fences, never for preparation.
struct ConcurrentWrite {
    State& state;
    file_pages::Source* source = nullptr;
    MutationWorkspace scratch;
    file_pages::WriteBatch replacement;
    Mutator mutator;
    GroupLeases leases;
    bool ready = false;
    unsigned domain_token = 0, publication_token = 0, publication_pages = 0;

    explicit ConcurrentWrite(State& s)
        : state(s),
          leases(s.mutator.groups(),
              {&s,
               [](void* p, unsigned group) { return static_cast<State*>(p)->groups[group].lock(); },
               [](void* p, unsigned group) { static_cast<State*>(p)->groups[group].unlock(); }}) {}

    long begin_publication(unsigned pages) {
        auto& domain = state.files;
        publication_pages = pages * (domain.base() % cache::page_size ? 2 : 1);
        // Begin helping below the hard limit, outside publication/domain leases.
        // Delay grows with local pressure; unrelated devices do not impose it.
        if (const auto pause = cache::dirty_delay(*domain.backing(), publication_pages)) {
            domain.lock();
            const auto progress = domain.writeback(unsigned(tuning::get(tuning::writeback_pages)));
            domain.unlock();
            if (progress.error && progress.error != -TU_EAGAIN)
                return progress.error;
            thread::sleep_until(clock::now() + pause);
        }
        for (;;) {
            if (replacement.layout_change)
                domain.lock();
            else if (!domain.gate.lock_shared(domain_token))
                return -TU_EINTR;
            const auto error = cache::begin_shared_publication(*domain.backing(), publication_pages,
                                                               publication_token, domain.epoch());
            if (!error) {
                tuning::ext2_publication(true);
                return 0;
            }
            unlock_publication_domain();
            if (error != -TU_EAGAIN)
                return error;
            // No publication/domain lease survives progress. Exclusive domain
            // admission waits for every publisher before flushing shared data.
            domain.lock();
            const auto progress = domain.writeback(unsigned(tuning::get(tuning::writeback_pages)));
            const auto flushed = progress.error;
            domain.unlock();
            if (flushed && flushed != -TU_EAGAIN)
                return flushed;
            thread::reschedule_if_needed();
        }
    }

    void unlock_publication_domain() {
        auto& domain = state.files;
        if (replacement.layout_change)
            domain.unlock();
        else
            domain.gate.unlock_shared(domain_token);
    }

    void end_publication() {
        tuning::ext2_publication(false);
        cache::end_shared_publication(*state.files.backing(), publication_pages, publication_token);
        unlock_publication_domain();
    }

    long initialize_counts() { // Domain and lifecycle read lease held.
        Lock lock(state.accounting);
        if (state.counts_valid)
            return 0;
        uint8_t raw[20];
        if (auto error = state.writer.read(1024, raw, sizeof(raw)))
            return error;
        auto value = [&](unsigned at) {
            return uint32_t(raw[at]) | uint32_t(raw[at + 1]) << 8 | uint32_t(raw[at + 2]) << 16 |
                   uint32_t(raw[at + 3]) << 24;
        };
        state.reserved_blocks = value(8);
        state.free_blocks = value(12);
        state.free_inodes = value(16);
        state.counts_valid = true;
        return 0;
    }

    long initialize() {
        if (ready)
            return 0;
        auto& s = state;
        auto reader = s.writer.reader();
        reader.context = this;
        reader.read = [](void* p, uint64_t offset, void* data, size_t bytes) {
            auto& s = static_cast<ConcurrentWrite*>(p)->state;
            s.files.lock();
            const auto error = s.writer.read(offset, data, bytes);
            s.files.unlock();
            return !error;
        };
        const auto error = s.mutator.session(
            mutator,
            {reader, this,
             [](void* p, uint64_t offset, const void* data, size_t bytes) {
                 auto& op = *static_cast<ConcurrentWrite*>(p);
                 return op.state.writer.write(offset, data, bytes, op.source);
             },
             [](void* p) {
                 auto& s = static_cast<ConcurrentWrite*>(p)->state;
                 s.files.lock();
                 const auto error = s.writer.flush();
                 s.files.unlock();
                 return error;
             },
             [](void* p, long error) {
                 static_cast<ConcurrentWrite*>(p)->state.writer.poison(error);
             },
             [](void* p, unsigned pages) {
                 return static_cast<ConcurrentWrite*>(p)->begin_publication(pages);
             },
             [](void* p) { static_cast<ConcurrentWrite*>(p)->end_publication(); }, !TUNIX_FS_SYNC,
             nullptr, !TUNIX_FS_SYNC,
             [](void* p, const file_pages::WritePage* pages, unsigned count) -> long {
                 auto& op = *static_cast<ConcurrentWrite*>(p);
                 if (!op.source)
                     return -TU_EINVAL;
                 op.state.files.lock();
                 const auto error = op.replacement.prepare(*op.source, pages, count);
                 op.state.files.unlock();
                 return error;
             },
             [](void* p) { return static_cast<ConcurrentWrite*>(p)->replacement.publish(); },
             [](void* p) {
                 auto& op = *static_cast<ConcurrentWrite*>(p);
                 op.state.files.lock();
                 op.replacement.finish();
                 op.state.files.unlock();
             }},
            scratch,
            {this,
             [](void* p, unsigned group) {
                 return static_cast<ConcurrentWrite*>(p)->leases.require(group);
             },
             [](void* p, int blocks, int inodes, bool reserved) -> long {
                 auto& s = static_cast<ConcurrentWrite*>(p)->state;
                 Lock lock(s.accounting);
                 const int64_t b = int64_t(s.free_blocks) + blocks;
                 const int64_t i = int64_t(s.free_inodes) + inodes;
                 if (b < 0 || i < 0 || (blocks < 0 && !reserved && b < s.reserved_blocks))
                     return -TU_ENOSPC;
                 if (uint64_t(b) > s.mutator.blocks() || uint64_t(i) > s.mutator.inodes())
                     return -TU_EIO;
                 s.free_blocks = uint32_t(b);
                 s.free_inodes = uint32_t(i);
                 return 0;
             },
             [](void* p) {
                 auto& s = static_cast<ConcurrentWrite*>(p)->state;
                 Lock lock(s.accounting);
                 uint8_t counters[8];
                 for (unsigned i = 0; i < 4; ++i) {
                     counters[i] = s.free_blocks >> (i * 8);
                     counters[i + 4] = s.free_inodes >> (i * 8);
                 }
                 return s.writer.write(1024 + 12, counters, sizeof(counters),
                                       static_cast<ConcurrentWrite*>(p)->source);
             }});
        ready = !error;
        return error;
    }
};

struct WriteScratch {
    State& state;
    memory::ScratchAllocation backing;
    ConcurrentWrite* operation = nullptr;

    explicit WriteScratch(State& s) : state(s) {
        storage_profile::Scope profile(storage_profile::Phase::ext2_scratch,
                                       sizeof(ConcurrentWrite));
        if (s.session_wait.wait(
                [](void* p) {
                    auto& s = *static_cast<State*>(p);
                    auto count = __atomic_load_n(&s.sessions, __ATOMIC_RELAXED);
                    while (count < 8)
                        if (__atomic_compare_exchange_n(&s.sessions, &count, count + 1, false,
                                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                            return true;
                    return false;
                },
                &s) != thread::WaitResult::ready)
            return;
        backing = memory::acquire_scratch((sizeof(ConcurrentWrite) + 4095) / 4096);
        if (backing.base)
            operation = new (backing.base) ConcurrentWrite(s);
        if (!operation) {
            __atomic_sub_fetch(&s.sessions, 1u, __ATOMIC_RELEASE);
            s.session_wait.wake_one();
        }
    }

    ~WriteScratch() {
        storage_profile::Scope profile(storage_profile::Phase::ext2_scratch_free,
                                       sizeof(ConcurrentWrite));
        if (!operation)
            return;
        operation->~ConcurrentWrite();
        memory::release_scratch(backing);
        __atomic_sub_fetch(&state.sessions, 1u, __ATOMIC_RELEASE);
        state.session_wait.wake_one();
    }
};

// A null transfer reserves blocks through the same inode and cache publication path.
long write_transfer(vfs::File& file, vfs::Transfer* transfer, size_t bytes, uint64_t offset,
                    int64_t* final, vfs::FileSizeLimit* allocation_limit = nullptr) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::ext2_write, bytes);
    auto& s = state(*file.node);
    auto& node = cached(*file.node);
    Lock reservation(node.writes);
    {
        Lock metadata(node.metadata);
        if (node.images)
            return -TU_ETXTBSY;
    }
    if (offset == UINT64_MAX)
        offset = node.disk.size; // Append reservation spans this entire call.
    if (transfer && !transfer->file_size.limit_write(offset, bytes))
        return -TU_EFBIG;
    const uint64_t limit = transfer ? INT64_MAX : s.volume().max_file_size();
    if (offset > limit || bytes > limit - offset)
        return -TU_EFBIG;
    if (allocation_limit && !allocation_limit->allow_growth(node.disk.size, offset + bytes))
        return -TU_EFBIG;
    WriteScratch session(s);
    if (!session.operation)
        return -TU_ENOMEM;
    session.operation->source = &node.pages;
    vfs::ReadBuffer storage(transfer ? bytes : 0);
    size_t done = 0;
    long error = 0;
    bool edited = false;
    while (done < bytes) {
        auto amount = bytes - done < 16 * s.volume().block_bytes() ? bytes - done
                                                                   : 16 * s.volume().block_bytes();
        if (transfer) {
            if (amount > storage.size())
                amount = storage.size();
            if (!transfer->in(transfer->context, done, storage.data(), amount)) {
                error = -TU_EFAULT;
                break;
            }
        }
        {
            unsigned token;
            if (!s.io.lock_shared(token)) {
                error = -TU_EINTR;
                break;
            }

            struct Chunk {
                State& state;
                CachedInode& node;
                ConcurrentWrite& operation;
                unsigned token;

                ~Chunk() {
                    operation.leases.reset();
                    node.access.unlock();
                    state.io.unlock_shared(token);
                }
            } chunk{s, node, *session.operation, token};

            if (!node.access.lock())
                debug::panic("ext2", "invalid write context");
            if (!transfer) {
                s.files.lock();
                error = s.volume().has_storage(node.disk, offset + done, amount);
                s.files.unlock();
                if (error < 0)
                    break;
                if (error) {
                    done += amount;
                    continue; // No cache or allocation-group state to change.
                }
            }
            auto& operation = *session.operation;
            if (!(error = operation.initialize())) {
                for (;;) {
                    if ((error = operation.leases.begin()))
                        break;
                    s.files.lock();
                    error = operation.initialize_counts();
                    if (!error)
                        error = user::revoke_file(node.pages, 0, UINT64_MAX,
                                                  user::FileRevoke::write_protect);
                    if (!error)
                        error = prepare_write(node, offset + done, amount);
                    s.files.unlock();
                    if (error)
                        break;
                    Inode changed = node.disk;
                    // Explicit per-description sync follows publication below.
                    {
                        storage_profile::Scope mutate(storage_profile::Phase::ext2_mutate, amount);
                        const auto window = unsigned(tuning::get(tuning::ext2_reservation_blocks));
                        const auto now = timestamp();
                        if (transfer)
                            error = operation.mutator.write(changed, offset + done, storage.data(),
                                                            amount, now, false, false, window);
                        else
                            error = operation.mutator.reserve(changed, offset + done, amount, now,
                                                              window);
                    }
                    s.files.lock();
                    publish(node, changed); // Privilege removal may precede a preparation retry.
                    s.files.unlock();
                    // A restart adds a group or grows the saved lease list.
                    if (operation.leases.restart())
                        continue;
                    if (error == -TU_E2BIG && amount > 4096) {
                        amount /= 2;
                        continue;
                    }
                    break;
                }
            }
        }

        if (error < 0)
            break;
        edited = true;
        done += size_t(error);
    }
    // One persistence boundary per synchronous write call, including a short
    // accepted prefix before a later copy/preparation failure. Publication and
    // group leases have ended; only the inode's write reservation remains.
    const auto flags = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE);
    if (edited && (flags & TU_O_SYNC)) {
        const auto intent =
            (flags & TU_O_SYNC) == TU_O_SYNC ? vfs::SyncIntent::full : vfs::SyncIntent::data;
        const auto synced = sync_file(file, intent);
        if (synced)
            return synced; // No successful byte count may imply a failed fence succeeded.
    }
    if (final && done)
        *final = int64_t(offset + done);
    if (!transfer)
        return error < 0 ? error : 0; // An accepted prefix cannot promise the remaining space.
    return done ? long(done) : error;
}

long allocate_file(vfs::File& file, uint64_t offset, uint64_t length, vfs::FileSizeLimit& limit) {
    return write_transfer(file, nullptr, length, offset, nullptr, &limit);
}

long write_at(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset) {
    if (offset > INT64_MAX)
        return -TU_EINVAL;
    return write_transfer(file, &transfer, bytes, offset, nullptr);
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t offset;
    if (!vfs::position_begin(file, offset))
        return -TU_EINTR;
    const bool append = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_APPEND;
    const auto result =
        write_transfer(file, &transfer, bytes, append ? UINT64_MAX : uint64_t(offset), &offset);
    vfs::position_end(file, offset);
    return result;
}

long read_at(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::ext2_read, bytes);
    if (offset > INT64_MAX || bytes > uint64_t(INT64_MAX) - offset)
        return -TU_EINVAL;
    size_t done = 0;
    const auto advice = __atomic_load_n(&file.read_advice, __ATOMIC_RELAXED);
    vfs::ReadBuffer storage(bytes);
    auto* buffer = storage.data();
    while (done < bytes) {
        size_t amount;
        long error;
        auto& node = cached(*file.node);
        auto& pages = node.pages;
        const bool parallel = tuning::get(tuning::parallel_reads);
        error = -TU_EAGAIN;
        if (parallel) {
            // The inode read lease stabilizes size/layout against writers. A
            // resident lease pins and locks the actual bytes. Neither lookup
            // needs the mount-wide alias/fill workspace.
            uint64_t token;
            if (enter_data(&node, false, token))
                return done ? long(done) : -TU_EINTR;
            const auto at = offset + done;
            const auto available = at < pages.size ? pages.size - at : 0;
            amount = bytes - done < storage.size() ? bytes - done : storage.size();
            if (available < amount)
                amount = size_t(available);
            error = amount ? pages.read_resident(at, buffer, amount, true) : 0;
            if (!error && amount && advice != TU_FADV_RANDOM && pages.domain->gate.try_lock()) {
                cache::observe_read(pages.cache, at, at + amount, pages.size / 4096 * 4096, 0,
                                   advice == TU_FADV_SEQUENTIAL);
                pages.domain->unlock();
            }
            leave_data(&node, false, token);
        }
        if (error == -TU_EAGAIN) {
            DataRead guard(*file.node);
            // A truncate may have intervened since the resident probe.
            const auto at = offset + done;
            const auto available = at < pages.size ? pages.size - at : 0;
            amount = bytes - done < storage.size() ? bytes - done : storage.size();
            if (available < amount)
                amount = size_t(available);
            error = amount ? pages.read(at, buffer, amount, advice) : 0;
        }
        if (!amount)
            break;
        if (error)
            return done ? long(done) : error;
        // No filesystem I/O lease survives this potentially disk-backed fault.
        if (!transfer.out(transfer.context, done, buffer, amount))
            return done ? long(done) : -TU_EFAULT;
        done += amount;
    }
    return long(done);
}

void prefetch(vfs::File& file, uint64_t offset, uint64_t length) {
    cached(*file.node).pages.request_prefetch(offset, length);
}

const vfs::Operations regular{.read = read,
                              .write = nullptr,
                              .ioctl = nullptr,
                              .release = nullptr,
                              .read_at = read_at,
                              .prefetch = prefetch};
const vfs::Operations mutable_regular{.read = read,
                                      .write = write,
                                      .ioctl = nullptr,
                                      .release = close_regular,
                                      .open = open_regular,
                                      .truncate = truncate_file,
                                      .sync = sync_file,
                                      .read_at = read_at,
                                      .write_at = write_at,
                                      .prefetch = prefetch,
                                      .allocate = allocate_file,
                                      .append_at_end = [](vfs::File& file, vfs::Transfer& transfer,
                                                          size_t bytes) {
                                          return write_transfer(file, &transfer, bytes, UINT64_MAX,
                                                                nullptr);
                                      }};
const vfs::Operations directory{};

long open_directory(vfs::File& file, unsigned) {
    file.writeback_error_seen = state(*file.node).files.backing()->errors.sample();
    return 0;
}

const vfs::Operations mutable_directory{.read = nullptr,
                                        .write = nullptr,
                                        .ioctl = nullptr,
                                        .release = nullptr,
                                        .open = open_directory,
                                        .sync = sync_file};

void initialize_inode(State& s, CachedInode& object, const Inode& disk) {
    object.disk = disk;
    object.node = {&s.mount,
                   disk.number,
                   disk.mode,
                   0,
                   nullptr,
                   size_t(disk.size),
                   (disk.mode & TU_S_IFMT) == TU_S_IFIFO ? &ipc::fifo_operations
                   : (disk.mode & TU_S_IFMT) == TU_S_IFREG
                       ? (s.writable ? &mutable_regular : &regular)
                       : (s.writable ? &mutable_directory : &directory)};
    object.node.metadata_lock = &object.metadata;
    object.node.uid = disk.uid;
    object.node.gid = disk.gid;
    object.node.destroy = [](vfs::Node* p) {
        auto* object = reinterpret_cast<CachedInode*>(p);
        auto& s = state(*p);
        object->pages.destroy(s.writable && !object->disk.links);
        if (s.writable && !object->disk.links) {
            Exclusive io(s);
            auto error = s.mutator.drop(object->disk, timestamp(),
                                        unsigned(tuning::get(tuning::ext2_reclaim_blocks)));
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
                DependencyOwner tracking(s, n.pages);
                auto changed = n.disk;
                const auto result =
                    s.mutator.write(changed, offset, data, bytes, timestamp(), false, false,
                                    unsigned(tuning::get(tuning::ext2_reservation_blocks)));
                publish(n, changed);
                return result < 0 ? result : size_t(result) == bytes ? 0 : -TU_EIO;
            });
        object.pages.range = [](void* p, uint64_t offset, uint64_t maximum,
                                file_pages::Range& result) {
            auto& n = *static_cast<CachedInode*>(p);
            return state(n.node).volume().range(n.disk, offset, maximum, result);
        };
        object.pages.enter = enter_data;
        object.pages.leave = leave_data;
        object.pages.try_enter_read = try_enter_read;
        object.node.file_source = &object.pages;
    }

    vfs::retain(s.mount);
    s.inodes.insert(object, object.disk.number);
}

long intern(State& s, const Inode& disk, vfs::Node*& output) {
    auto find = [&]() {
        auto* p = s.inodes.find(disk.number);
        if (!p)
            return false;
        vfs::retain(p->node);
        output = &p->node;
        return true;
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
            // Pinned and dirty inodes can temporarily exceed the shrink target.
            // Disk free-space errors belong to the allocator; the cache uses
            // ordinary fallible kernel allocations and reclaims eligible nodes.
            cache_inode(s, *prepared);
            vfs::retain(prepared->node);
            output = &prepared->node;
            published = true;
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

void cache_entry(State& s, Dentry& d, bool directory_changed = true) {
    vfs::retain(d.entry);
    s.names.insert(d.entry, directory_changed);
    vfs::link_name(s, d);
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
    // Read-only mounts need the same stable name identity as writable ones:
    // namespace covers and retained directory FDs must find the same dentry.
    if (parent) {
        Lock lock(s.mutex);
        if (auto* existing = s.names.find(*parent, name)) {
            out = vfs::Path(existing);
            return 0;
        }
        if (s.closing)
            return -TU_ENOENT;
        cache_entry(s, *d, false);
    }
    out = static_cast<vfs::Path&&>(prepared);
    return 0;
}

// Called under the mount writer; the returned pins must retire after unlocking.
void uncache(State& s, vfs::Dentry& d, vfs::Path& retired, vfs::Node*& orphan) {
    Lock lock(s.mutex);
    vfs::unlink_name(s, reinterpret_cast<Dentry&>(d));
    --s.entry_count;
    s.names.remove(d);
    d.linked = false;
    retired = vfs::Path::adopt(&d);
    auto& node = cached(*d.node);
    if (!node.disk.links) {
        s.inodes.remove(node);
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
    auto result = s.names.lookup(parent, name, out);
    if (result != -TU_EAGAIN)
        return result;
    Lock fill(s.names.fill_gate(parent, name));
    result = s.names.lookup(parent, name, out);
    if (result != -TU_EAGAIN)
        return result;
    vfs::prune_metadata(s, [](const CachedInode& item) { return item.disk.links != 0; });
    LifecycleReader lifecycle(s);
    Volume::DirectoryMatch match;
    unsigned token;
    s.files.lock_shared(token);
    result = s.volume().lookup_entry(inode(*parent.node), name, match);
    s.files.unlock_shared(token);
    if (result) {
        if (result == -TU_ENOENT)
            s.names.remember_absent(parent, name);
        return result;
    }

    // Structural edits are still excluded by lifecycle. Interning a new regular
    // inode links a page source into the domain and requires exclusive admission.
    s.files.lock();

    struct Unlock {
        file_pages::Domain& domain;

        ~Unlock() {
            domain.unlock();
        }
    } unlock{s.files};

    Inode disk;
    if (auto error = s.volume().load_entry(match, disk))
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
        const unsigned expected = file_type(disk.mode);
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

// The image lease excludes writers for this inode. Faults read through its
// canonical page owner while retaining the source path and filesystem domain.
long image_read(const vfs::Node& node, uint64_t offset, void* out, size_t bytes) {
    auto& inode = cached(node);
    uint64_t token;
    if (auto error = enter_data(&inode, false, token))
        return error;
    auto error = inode.pages.read_resident(offset, out, bytes, true);
    if (error == -TU_EAGAIN) {
        inode.pages.domain->lock();
        error = inode.pages.read(offset, out, bytes);
        inode.pages.domain->unlock();
    }
    leave_data(&inode, false, token);
    return error;
}

long create(vfs::Dentry& parent, const char* name, uint32_t mode, uint32_t uid, uint32_t gid,
            unsigned mask, const char* target, vfs::Path& out) {
    auto& s = state(*parent.node);
    vfs::prune_metadata(s, [](const CachedInode& item) { return item.disk.links != 0; });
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
        error = s.closing ? -TU_ENOENT : 0;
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
    return 0;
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
    return 0;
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
        error = s.closing ? -TU_ENOENT : 0;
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
    return 0;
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
    {
        Lock index(s.mutex);
        s.names.remove(source);
        source.parent = &destination;
        for (unsigned i = 0; (source.mutable_name[i] = name[i]); ++i) {
        }
        s.names.insert(source);
    }
    vfs::release(previous); // old_parent retains it until after the I/O lock.
    return 0;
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
    return 0;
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
    return 0;
}

long can_unmount(const vfs::Node& node) {
    auto& s = state(node);
    if (!s.mutex.try_lock())
        return -TU_EBUSY;
    const long error = vfs::cache_idle(s) ? 0 : -TU_EBUSY;
    s.mutex.unlock();
    return error;
}

long synchronize(const vfs::Node& node) {
    auto& s = state(node);
    Exclusive io(s);
    return s.writable ? s.mutator.sync() : 0;
}

const vfs::Mutations mutations{create, remove, link, rename, attributes};

long information(const vfs::Node& node, tunix_fs_info& out) {
    auto& s = state(node);
    Shared lifecycle(s);
    Lock counters(s.accounting);
    // Structural edits invalidate the aggregate cache. Read canonical buffered
    // superblock bytes when necessary; never force writeback for observation.
    uint32_t reserved, free_blocks, free_inodes;
    if (s.writable && s.counts_valid) {
        reserved = s.reserved_blocks;
        free_blocks = s.free_blocks;
        free_inodes = s.free_inodes;
    } else {
        uint8_t raw[20];
        const auto error = s.writable ? s.writer.read(1024, raw, sizeof(raw))
                                      : s.view.read(1024, raw, sizeof(raw));
        if (error)
            return error;
        auto value = [&](unsigned at) {
            return uint32_t(raw[at]) | uint32_t(raw[at + 1]) << 8 | uint32_t(raw[at + 2]) << 16 |
                   uint32_t(raw[at + 3]) << 24;
        };
        reserved = value(8);
        free_blocks = value(12);
        free_inodes = value(16);
    }
    const auto& volume = s.volume();
    if (free_blocks > volume.blocks() || free_inodes > volume.inodes() ||
        reserved > volume.blocks())
        return -TU_EIO;
    out.block_bytes = out.fragment_bytes = volume.block_bytes();
    out.blocks = volume.blocks();
    out.blocks_free = free_blocks;
    out.blocks_available = free_blocks > reserved ? free_blocks - reserved : 0;
    out.inodes = volume.inodes();
    out.inodes_free = out.inodes_available = free_inodes;
    out.name_max = 255;
    out.flags = s.writable ? 0 : TU_FS_READONLY;
    __builtin_memcpy(out.type, "ext2", 5);
    return 0;
}

const vfs::Filesystem operations{
    "ext2",     lookup,      enumerate, true,       true, authorize,   metadata,    readlink,
    image_read, image_begin, image_end, &mutations, acl,  information, synchronize, can_unmount, true};
const vfs::Filesystem writable_operations{
    "ext2",     lookup,      enumerate, true,       true, authorize,   metadata,    readlink,
    image_read, image_begin, image_end, &mutations, acl,  information, synchronize, can_unmount, true};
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
    vfs::register_metadata(s->shrinker, s, [](void* p) {
        vfs::prune_metadata(
            *static_cast<State*>(p), [](const CachedInode& item) { return item.disk.links != 0; },
            true);
    });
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
    s->mount.publication_changed = [](vfs::Mount& mount) {
        block::observation::mounted(mount.storage_observation,
                                    mount.published_views || mount.attached,
                                    mount.published_roots || (mount.attached && !mount.covered));
    };
    s->mount.nosuid = nosuid;
    s->mount.read_only = false;
    s->mount.filesystem = &writable_operations;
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
            if (!state.io.lock())
                return -TU_EINTR;
            if (!state.mutations.lock()) {
                state.io.unlock();
                return -TU_EINTR;
            }
            state.files.lock();
            const auto error =
                !state.power_ready || state.orphans ? -TU_EBUSY : state.mutator.sync();
            if (error) {
                state.files.unlock();
                state.mutations.unlock();
                state.io.unlock();
                return error;
            }
            return 0; // Keep exclusion through the firmware transition.
        },
        [](void* context) {
            auto& s = *static_cast<State*>(context);
            s.files.unlock();
            s.mutations.unlock();
            s.io.unlock();
        },
        [](void* context) { return static_cast<State*>(context)->mutator.close(); }};
    if (!power::add(s->power_storage)) {
        reset();
        return -TU_ENOSPC;
    }

    const char* stage = "partition";
    long error = s->writer.open_partition(device, number);
    if (!error) {
        s->files.bind(s->writer, s->mutations);
        s->files.metadata_dependencies = !TUNIX_FS_SYNC;
    }
    if (!error) {
        stage = "mutation workspace";
        s->mutation_workspace = allocate<MutationWorkspace>();
        if (!s->mutation_workspace)
            error = -TU_ENOMEM;
    }
    if (!error) {
        stage = "writable volume";
        error = s->mutator.open(
            {s->writer.reader(), s,
             [](void* p, uint64_t offset, const void* data, size_t bytes) {
                 auto& state = *static_cast<State*>(p);
                 return state.writer.write(offset, data, bytes, state.tracking);
             },
             [](void* p) { return static_cast<State*>(p)->writer.flush(); },
             [](void* p, long error) { static_cast<State*>(p)->writer.poison(error); },
             [](void* p, unsigned pages) {
                 return static_cast<State*>(p)->writer.begin_edit(pages);
             },
             [](void* p) { static_cast<State*>(p)->writer.end_edit(); }, !TUNIX_FS_SYNC,
             [](void*) { thread::reschedule_if_needed(); }, !TUNIX_FS_SYNC,
             [](void* p, const file_pages::WritePage* pages, unsigned count) -> long {
                 auto& state = *static_cast<State*>(p);
                 const auto error = state.tracking
                                        ? state.replacement.prepare(*state.tracking, pages, count)
                                        : -TU_EINVAL;
                 return error;
             },
             [](void* p) { return static_cast<State*>(p)->replacement.publish(); },
             [](void* p) { static_cast<State*>(p)->replacement.finish(); }},
            s->workspace, *s->mutation_workspace);
    }
    if (!error) {
        s->writable = true;
        stage = "allocation-group leases";
        const auto count = s->mutator.groups();
        s->groups = static_cast<thread::Mutex*>(
            memory::allocate(sizeof(thread::Mutex) * count, alignof(thread::Mutex)));
        if (!s->groups)
            error = -TU_ENOMEM;
        else
            for (unsigned i = 0; i < count; ++i)
                new (&s->groups[i]) thread::Mutex{};
    }
    Inode root;
    if (!error) {
        stage = "root inode";
        error = s->volume().inode(2, root);
    }
    if (!error) {
        stage = "root path";
        error = make_path(*s, root, "", nullptr, root_);
    }
    if (error) {
        KLOG(error, "ext2", "%s admission failed error=-%u", stage, uint64_t(-error));
        reset();
        return error;
    }
    vfs::register_metadata(s->shrinker, s, [](void* p) {
        vfs::prune_metadata(
            *static_cast<State*>(p), [](const CachedInode& item) { return item.disk.links != 0; },
            true);
    });
    s->mount.root = root_.get();
    s->mount.storage_observation = s->writer.describe_filesystem(TU_FS_EXT2, s->mount.device);
    {
        Exclusive io(*s);
        s->power_ready = true;
    }
    return 0;
}

long Filesystem::open_readonly(const block::Device& device, unsigned number, bool nosuid) {
    partition::ReadOnlyView view;
    if (auto error = view.open_partition(device, number))
        return error;
    partition::Entry entry{};
    entry.sectors = view.reader().sectors;
    const auto error = open(view, entry);
    if (!error)
        state_->mount.nosuid = nosuid;
    if (!error)
        state_->mount.storage_observation =
            state_->view.describe_filesystem(TU_FS_EXT2, state_->mount.device);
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
            if (!vfs::cache_idle(s, true, binding))
                return -TU_EBUSY;
            if (s.writable)
                if (auto e = s.mutator.close())
                    return e;
            // Keep media ownership until normal final object reclamation below.
            s.names.close();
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
    vfs::unregister_metadata(s->shrinker);
    CachedInode* retired = nullptr;
    Dentry* entries;
    {
        Lock lock(s->mutex);
        s->names.close();
        s->closing = true;
        entries = s->entries;
        s->entries = nullptr;
        retired = s->inodes.drain();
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
