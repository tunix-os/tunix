// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace kernel::cap_profile {
struct Generation;
struct RemoteSession;
}

#include <kernel/virtual_memory.hpp>
#include <kernel/object_index.hpp>
#include <kernel/cpu_bitmap.hpp>
#include <kernel/wait.hpp>
#include <kernel/user_regions.hpp>
#include <kernel/user_layout.hpp>
#include <kernel/workload_resources.hpp>
#include <kernel/vfs_image.hpp>

namespace kernel::vfs {
struct File;
struct FileSizeLimit;
struct Transfer;
struct ResidentIo;
}

namespace kernel::file_pages {
struct Source;
}

namespace kernel::user::owned {
struct Page;
}

namespace kernel::vm::compressed {
struct Scratch;
}

namespace kernel::user {
constexpr uintptr_t bottom = 0x10000;
constexpr uintptr_t top = 0x00007ffffffff000ull;
constexpr uintptr_t stack_top = top - 4096;
constexpr size_t initial_stack_bytes = 64 * 1024;
constexpr size_t stack_guard_bytes = 1024 * 1024;

enum Permission : unsigned { read = 1, write = 2, execute = 4 };

/**
 * Topology writers exclude faults/copies; shared leases pin regions and ancestors.
 * Within a shared lease, acquire at most one page domain, through copy/shootdown.
 * IRQ/IPI handlers never acquire this lock.
 */
struct SharedAttachment {
    void* context = nullptr;
    uintptr_t address = 0;
    size_t bytes = 0;
    void (*retain)(void*) = nullptr;
    void (*release)(void*) = nullptr;
};

/** Immutable after publication. Shared code and its syscall numbers have one ABI. */
enum class ExecutionAbi : uint8_t { native, linux_x86_64 };

/** Reference-counted address space with topology leases and sharded page locks. */
struct Space {
    // Set at most once. Background collapse and file revocation can observe
    // this while the sole process enters an application from an existing VM.
    workload::Controller* controller = nullptr;
    size_t table_bytes = 0; ///< Retained user ancestors charged after admission.

    workload::Controller* budget() const {
        return __atomic_load_n(&controller, __ATOMIC_ACQUIRE);
    }

    void assign_budget(workload::Controller* next) {
        workload::retain_controller(next);
        __atomic_store_n(&controller, next, __ATOMIC_RELEASE);
    }

    // Pinned by this exec image. Ordinary fork starts a new, unprofiled space.
    cap_profile::RemoteSession* remote_session =
        nullptr; // Owned by this image; ordinary fork starts empty.
    cap_profile::Generation* cap_generation = nullptr;
    bool image_code_only = false; ///< Only admitted ELF code or explicitly granted native JIT.
    bool restricted_code = false; ///< Application ceiling requires ELF or native JIT publication.
    ExecutionAbi abi = ExecutionAbi::native;
    const char* linux_program = nullptr; ///< Borrowed from the process domain until VM retirement.
    uintptr_t linux_auxv =
        0; ///< Own initial stack, only for Linux inspection, never trusted input.
    size_t linux_auxv_bytes = 0;
    uintptr_t program_break = 0; ///< Linux brk in bytes. Writers serialize on image_lock.

    bool admitted_code_only() const {
        return image_code_only || restricted_code;
    }

    bool jit_disabled = false; ///< Irreversible opt-out inherited by fork and exec.
    size_t draft_bytes = 0;    ///< Writable code in preparation excludes foreign CLONE_VM owners.
    uint64_t cap_accounts = 0; ///< Exact account provider admitted for remote authentication.
    uint64_t cap_compatibility = 0; ///< Exact compatibility provider at profiled exec.
    uint64_t cap_network = 0;
    thread::RwLock topology;
    unsigned resize_blocks = 0; ///< Temporary admission barriers; each resizer owns a count.
    thread::WaitQueue resize_queue;
    static constexpr unsigned domain_count = 32;

    struct alignas(64) PageDomain {
        thread::Mutex mutex;
    };

    PageDomain domains[domain_count];
    RegionIndex regions;
    ObjectIndex huge;          ///< Deposited PTE tables at 2 MiB leaf bases. Topology protected.
    unsigned thp_disabled = 0; ///< Process opt-out. Protected by the topology lock.
    Space* promotion_next = nullptr;
    Space** promotion_link = nullptr; ///< Weak, unlinked on final space release.
    uintptr_t promotion_cursor = 0,
              promotion_end = 0; ///< Queued PMD interval under promotion lock.
    ObjectIndex attachments;     ///< SysV attachment records keyed by exclusive end VA.
    uint64_t generation = 0;     ///< Incremented on successful topology/permission edits.
    uint64_t root = 0;           ///< Kernel-side page-table root physical address.
    uint64_t user_root = 0;      ///< Shared lower tables, private restricted supervisor tables.
    unsigned references = 1;
    SpinLock resident_pin_lock; ///< Short residency reservations, ordered after topology.
    ObjectIndex resident_pins;  ///< VA-keyed wait/monitor pins survive private COW replacement.
    thread::Mutex
        memory_lock_operation;       ///< Serialize residency preparation without holding topology.
    size_t locked_bytes = 0;         ///< Topology-protected charge, including preparation.
    bool future_memory_lock = false; ///< Topology-protected policy for new ordinary mappings.
    bool lock_policy_edit = false;   ///< Blocks new mappings during a combined CURRENT/FUTURE edit.
    unsigned lock_publications = 0;  ///< New extents being populated before returning to callers.
    unsigned process_owners = 1;     ///< Includes unpublished process creation reservations.
    size_t service_reservations = 0; ///< Includes inert addresses retained until VM teardown.
    size_t service_bytes = 0;        ///< Charge for prepared and retained inert pages, as bytes.
    size_t stream_history = 0;  ///< Retired stream VMA and leaf metadata, before page rounding.
    uint64_t stream_sink[2]{};  ///< Immutable zero and private discard frames for retired streams.
    size_t stream_aliases[2]{}; ///< Retired leaves per sink, under the VM topology lock.
    unsigned live_service_mappings = 0; ///< Topology lock; excludes inert retired rings.
    UserLayout layout;
    size_t page_count = 0;  ///< Resident leaf references, including inactive PROT_NONE.
    size_t paged_count = 0; ///< Nonpresent owned aliases; includes resident backing in peer spaces.
    size_t mmio_pages = 0;  ///< Topology-exclusive; excludes DMA RAM and terminal RAM.

    size_t resident_pages() const {
        auto resident = __atomic_load_n(&page_count, __ATOMIC_RELAXED) - mmio_pages;
        // Each mapped sink contributes one frame, independent of how many
        // retired stream addresses still point into it.
        for (auto aliases : stream_aliases)
            if (aliases)
                resident -= aliases - 1;
        return resident;
    }

    x86::CpuBitmap active_cpus;
    uintptr_t static_ifunc = 0; // Encoded main bias + 1 when userspace must finish IFUNC/RELRO.
    uintptr_t image_entry = 0, image_phdr = 0, image_base = 0, interpreter_base = 0;
    unsigned image_phnum = 0;
    uintptr_t initial_shadow = 0;
    uintptr_t checked_copy = 0; ///< Immutable executable helper; zero before ELF setup.
    uintptr_t tls_layout = 0;
    uintptr_t clock_page = 0;     ///< Permanent read-only kernel clock alias.
    uintptr_t main_stack_top = 0; ///< Fixed main-stack ceiling; topology lease required.
    uintptr_t main_stack_low = 0; ///< Lowest usable VMA address, or zero after withdrawal.
};

/** Install a small lazy main stack and a reserved, inaccessible low guard gap.
 * Growth moves the gap downward, preserving existing resident/COW pages.
 * Neither helper allocates stack data pages. Limits are bytes from the top;
 * callers snapshot process authority before acquiring the VM topology writer.
 */
bool create_main_stack(Space&, uintptr_t high, uint64_t limit);
bool grow_main_stack(Space&, uintptr_t address, uint64_t limit);
/// Snapshot the current process's soft limit, or zero for a foreign space.
uint64_t main_stack_limit(const Space&);
uint64_t memory_lock_limit(const Space&);

/**
 * Trusted device adapter only: caller owns the physical claim/backing and its
 * cache-compatible kernel alias. One fixed region; no COW, generic copies or futex.
 */
uintptr_t reserve_device(Space&, uint64_t physical, size_t bytes, memory::Cache, void* owner,
                         bool resident_ram = false);
/// As above, with a caller-owned frame vector pinned through revocation.
uintptr_t reserve_device_pages(Space&, const uint64_t* frames, size_t count, void* owner);
bool activate_device(Space&, uintptr_t address, void* owner, bool writable = true);
bool revoke_device(Space&, uintptr_t address, void* owner);

/**
 * Trusted service adapter owns backing through revocation/shootdown. These
 * reservations cannot be copied, futex-keyed or remapped. Fork inherits their
 * addresses as privately owned zeroed (closed) storage, never live authority.
 * Enrollment must serialize process-owner changes; these helpers alone do not
 * establish a process identity or authorize a client connection.
 */
uintptr_t reserve_service_mapping(Space&, uint64_t physical, size_t bytes, void* owner);
/// One contiguous user range over independently allocated RAM. The trusted
/// owner pins the immutable frame vector and pages through completed withdrawal.
uintptr_t reserve_service_pages(Space&, const uint64_t* frames, size_t count, void* owner);
/// System-wide retained service reservation charge, in pages.
size_t service_mapping_pages();
/// Prepay this space's isolated stream retirement frames before exposing a VA.
bool prepare_stream_close(Space&);
/// As for reserve_service_pages, with shared discard frames at fork/retirement.
uintptr_t reserve_stream_pages(Space&, const uint64_t* frames, size_t count, void* owner);
/** Reserve non-RAM pages from a validated host-visible device aperture.
 * Caller holds the provider lease and guarantees exclusive, cache-compatible
 * use through synchronous detach or close_stream_mappings(). No generic VM
 * copies, COW or descriptor sharing. Returns zero on failure. */
uintptr_t reserve_stream_window(Space&, uint64_t physical, size_t bytes, memory::Cache,
                                void* owner);
/// Retire one binding's unique stream bases under a single topology lease
/// and shootdown. An invalid owner or base fails before mutation. No allocation.
bool close_stream_mappings(Space&, const uintptr_t* bases, size_t count, void* owner);
bool activate_service_mapping(Space&, uintptr_t address, void* owner, unsigned permissions);
/** Activate private wired payload RAM for ordinary checked read/write buffers.
 * Only use for a process's own data pages, never peer-owned control records,
 * MMIO or DMA. Inherited and retired addresses cannot be used for copies. */
bool activate_service_buffer(Space&, uintptr_t address, void* owner);
/**
 * Swap live backing for adapter-prepared inert backing without creating a fault
 * window for a racing client. The service must first close admission and drain
 * access to the live backing. Both allocations remain adapter-owned. On success,
 * all CPUs have stopped using the old frames; the retired mapping stays readable
 * (and writable if originally writable) until explicit reclamation. Never recycle
 * its address or reactivate it while a client might still hold the old pointer.
 */
bool retire_service_mapping(Space&, uintptr_t address, void* owner, uint64_t inert_physical);
/**
 * Prepare VM-owned closed pages before exposure. close_service_mapping consumes them
 * under topology and shoots down without allocation; VM teardown owns them from
 * then on. Preparation failure leaves the mapping untouched. Without preparation,
 * close_service_mapping retains the allocate-before-commit behavior for private callers.
 */
bool prepare_service_mapping_close(Space&, uintptr_t address, void* owner);
bool close_service_mapping(Space&, uintptr_t address, void* owner);
bool revoke_service_mapping(Space&, uintptr_t address, void* owner);

bool install_copy_helper(Space&);
bool install_clock_page(Space&);
bool recover_copy_fault(const Space&, uintptr_t& instruction, uint64_t error);
/// Read-only VMA export in address order. Callback runs with the VM topology
/// pinned. It must not fault, allocate, block or retain region references.
bool visit_regions(Space&, void*,
                   bool (*)(void*, const Region&, bool shared, const char* guest_name));
bool valid_range(uintptr_t address, size_t bytes);
Space* create_space();
// Only the surviving thread carries a shadow return chain into a private child.
Space* fork_space(Space& parent, uintptr_t inherited_shadow = 0);
void retain_space(Space& space);
/**
 * Reserve another PROCESS owner under the same topology lock as terminal
 * activation. The lifecycle adapter must retire live terminal rings first.
 * Same-process threads do not change process ownership.
 */
bool share_process_space(Space& space);
void release_space(Space& space); // Last reference requires all CPUs off this root.
/**
 * Every lazy region retains the immutable image through split/fork/unmap.
 * A guest label must be permanent or borrowed from the worker's sealed
 * domain. Never pass a caller-owned string or supervisor path.
 */
bool map_image(Space& space, uintptr_t address, size_t bytes, unsigned permissions,
               const vfs::Image&, size_t file_offset, size_t file_bytes, size_t page_offset,
               const char* guest_name = nullptr);
/** Map an admitted ET_DYN image atomically at a randomized free load bias.
 * Reads/validates metadata outside VM locks. Clean complete pages share canonical
 * cache frames; relocations/data take private COW faults, tails/BSS stay zeroed.
 * Returns a base address or native -errno; no user copyout follows publication.
 */
/// A measured Linux DSO may lack a declaration, never a valid ELF layout.
/// Callers must verify catalog membership against the pinned description.
long map_library(Space&, const vfs::Image&, bool qualified = false,
                 const char* guest_name = nullptr);
/// Private, read-only source view used to parse ELF metadata without a file copy.
long map_image_view(Space&, uintptr_t hint, size_t bytes, unsigned permissions, const vfs::Image&,
                    uint64_t offset, unsigned placement = 0);
/// Diagnostic physical-frame/COW/lazy/split/fork qualification for a leased source.
bool image_mapping_self_test(const vfs::Image&);
/** Relaxed diagnostic totals, in order: library maps, shared/private fills, COW,
 * removed PTEs, marker refaults, second chances, reclaim scans and epoch retries.
 * Event counts are not unique physical-page or resident-RAM measurements. */
uint64_t image_metric(unsigned);
/** Transactional private-page pageout. Caller owns a logical page lease and a
 * resident codec workspace, without VM/backend locks. Zero means backing moved
 * to the compressed pool; negative errno preserves contents; withdrawn aliases may refault resident RAM. */
long compress_owned_page(owned::Page&, vm::compressed::Scratch&, bool age = false);

enum class FileRevoke { write_protect, reclaim, invalidate, truncate };
/// Caller owns the file domain; closes map publication and completes shootdowns.
/// Reclaim respects residency locks. Invalidate withdraws obsolete layouts.
/// Non-truncate operations use logical page ranges. Truncate uses first as byte EOF
/// and ignores count, preserving valid private COW prefixes.
long revoke_file(file_pages::Source&, uint64_t first, uint64_t count, FileRevoke,
                 bool age_images = false);
/** Immutable unmanaged cache owner only. Revoke reconstructible mappings and
 * invalidate one canonical page with fault admission closed through retirement.
 * No backend/VM locks on entry; private modified pages are retained. */
long reclaim_immutable_page(cache::Object&, uint64_t page, bool age = false);
long map_file(Space&, uintptr_t hint, size_t bytes, unsigned permissions, vfs::File&,
              file_pages::Source&, uint64_t offset, bool shared, unsigned allowed,
              unsigned placement = 0);
long sync_file_range(Space&, uintptr_t address, size_t bytes);
/// Page daemon: reconsider one previously populated anonymous span.
void promote_background();
/// Native, page-rounded advice. The distinct POSIX entry never discards bytes.
long memory_advice(Space&, uintptr_t address, size_t bytes, unsigned advice);
long thp_control(Space&, bool set, uint64_t disable = 0, uint64_t flags = 0);
long advise_range(Space&, uintptr_t address, size_t bytes, unsigned advice);
long memory_lock(Space&, uint64_t operation, uintptr_t address, size_t bytes, uint64_t limit);
bool map(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
uintptr_t map_anonymous(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                        Arena arena = Arena::mapping);
/** Thread context. Validate policy and exact draft ownership under topology.
 * Returns a query result, address, zero or a negative Tunix errno. */
long jit_control(Space&, unsigned operation, uintptr_t address, size_t bytes, uint32_t uid);
/// Permanently restrict executable transitions. Caller owns an exclusive image.
void restrict_code(Space&, bool keep_jit);

/// Snapshot usable main stack bytes, including growth up to the nearest mapping or limit.
bool main_stack_extent(Space&, uintptr_t& base, size_t& bytes);

long map_anonymous_checked(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                           Arena arena = Arena::mapping, unsigned placement = 0);
/// Relocate PTEs and their reverse mappings under one topology transaction.
long remap(Space&, uintptr_t address, size_t old_bytes, size_t new_bytes, uint64_t flags,
           uintptr_t destination);
/// Sample residency without faulting source pages. User output is copied outside VM locks.
long mincore(Space&, uintptr_t address, size_t bytes, uintptr_t output);
struct SharedCharge;
/// Reserve pinned RAM against the real UID and system wired-memory budgets.
/// Thread context. Returns null on pressure. Release the same count only
/// after the final alias and translation have been retired.
SharedCharge* reserve_wired_pages(uint32_t uid, size_t pages);
void release_wired_pages(SharedCharge&, size_t pages);

struct SharedObject;
/** Native transport defaults to resident backing. Ordinary POSIX/SysV objects
 * explicitly opt into paging; mapping flags alone do not establish eligibility. */
SharedObject* create_shared(size_t bytes, uint32_t uid, long& error, bool pageable = false,
                            bool memfd = false);
/// Read or modify the same pageable slots used by mapped aliases. Caller
/// leases the object in thread context. Offset advances by the transferred bytes.
long shared_io(SharedObject&, vfs::Transfer&, size_t bytes, uint64_t& offset, bool write,
               bool append);
/// Back a validated, nonempty memfd range without changing existing bytes.
/// The caller holds write authority. May block for page allocation and reclaim.
/// Returns negative errno on failure with the old extent intact.
long allocate_memfd(SharedObject&, size_t offset, size_t length, vfs::FileSizeLimit&);
uint64_t wired_shared_usage(bool objects);
void retain_shared(SharedObject& object);
void release_shared(SharedObject& object);
size_t shared_size(const SharedObject& object);
/// Nonblocking sample of populated slots, including compressed pages.
/// Requires a live object reference. Sparse holes consume no backing.
size_t shared_pages_backed(const SharedObject&);
uint64_t shared_identity(const SharedObject& object);
bool initialize_shared(SharedObject& unpublished, const void* data, size_t bytes);
/** Sleepable named-object extent transaction; caller retains object and checks
 * descriptor write authority. Preserve VA reservations, invalidate truncated
 * keys and complete shootdowns before retiring frames. Returns native -errno.
 * @see [Resize and admission contract](shared-memory.md)
 */
long resize_shared(SharedObject& object, size_t bytes, vfs::FileSizeLimit* limit = nullptr);
unsigned shared_seals(const SharedObject& object);
long seal_shared(SharedObject& object, unsigned seals);
/** Publish a shared reservation with its original descriptor rights ceiling.
 * beyond_eof is for resizable named objects only; native/SysV callers retain
 * strict current-extent admission. The caller retains object across retries.
 */
long map_shared(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                SharedObject& object, size_t offset, unsigned allowed,
                const SharedAttachment* attachment = nullptr, bool beyond_eof = false,
                unsigned placement = 0, bool private_copy = false);
/** Roll back only aliases of the expected object under one topology transaction.
 * Concurrent replacement with unrelated backing is left untouched. A false result
 * retains any remaining mapping pins until its owner unmaps or exits.
 */
bool unmap_shared_if(Space&, uintptr_t, size_t, uint64_t identity);
long detach_shared(Space& space, uintptr_t address);
long unmap_checked(Space& space, uintptr_t address, size_t bytes);

/**
 * Shared keys retain object/frame lifetime independently of the admitting VA.
 */
struct ResidentPin;
/// Residency observation under the pin index; caller retains the space/topology.
bool resident_pinned(Space&, uintptr_t address);

struct FutexKey {
    Space* space = nullptr;
    SharedObject* object = nullptr;
    uintptr_t address = 0;
    uint64_t offset = 0;
    const uint32_t* word = nullptr;
    bool wide = false;
    uint64_t frame = 0; ///< Original frame pin, retired after wait/monitor unsubscription.
    ResidentPin* resident_pin = nullptr; ///< VA reservation follows COW to its replacement frame.
    Backing* pinned_backing =
        nullptr; ///< Keeps original source/lease alive through a private wait.
    SharedObject* backing_object = nullptr; ///< Also retained for PRIVATE keys on shared storage.
    FutexKey* previous = nullptr;
    FutexKey* next = nullptr;
    bool invalidated = false; ///< Sticky truncation outcome; regrowth cannot revalidate a key.
};

bool acquire_futex_key(Space& space, uintptr_t address, bool private_key, FutexKey& key,
                       uint64_t& value, bool wide = false);
void release_futex_key(FutexKey& key);
bool load_futex_word(const FutexKey& key, uint64_t& value);

/** Optional nonblocking callbacks around a word transition. The interlock
 * follows VM locks and precedes any scheduler locks acquired by a callback. */
struct FutexTransition {
    void* context;
    void (*committed)(void*);
    SpinLock* interlock = nullptr;
    bool (*allowed)(void*) = nullptr;
    /// Optional distinct second lock. Caller orders the pair by bucket index.
    SpinLock* second = nullptr;
};

/** Compare and exchange a writable ordinary word under its VM read lease.
 * A shared key must still name the same object and byte offset. A committed
 * callback runs before preemption, under the optional interlock. */
bool exchange_futex_word(Space&, const FutexKey&, uint64_t& expected, uint64_t replacement,
                         const FutexTransition* transition = nullptr);
size_t mapped_bytes(Space&);
uintptr_t robust_unlock_helper(const Space&);
bool robust_unlock_committed(const Space&, uintptr_t ip, uint64_t flags);

// One sealed page covers 512 nested returns. Sealing and retiring each resident
// page invalidate its direct-map alias on every CPU. Charge deeper calls as
// they happen instead of paying those shootdowns for every short-lived thread.
constexpr size_t shadow_initial_bytes = 4096;
constexpr size_t shadow_stack_bytes = 8 * 1024 * 1024;
constexpr size_t shadow_reservation_bytes = shadow_stack_bytes + 8192;
/**
 * Returns the reserved range start; both end pages are guards. SSP starts at
 * base + 4096 + shadow_stack_bytes. Ordinary mmap/protect/copyout cannot mutate it.
 */
uintptr_t map_shadow_stack(Space& space);
/// Install one prepaid, sealed leaf in the owning guarded reservation.
bool populate_shadow_page(Space& space, uintptr_t base, uintptr_t page);
bool release_shadow_stack(Space& space, uintptr_t base);
bool write_shadow_stack(Space& space, uintptr_t address, uint64_t value);

/**
 * Caller owns a live task's shadow reservation. Only that task's exec/retirement
 * can replace/release it; ordinary unmap/protect cannot. No VM lock on return.
 */
constexpr bool valid_shadow_stack(uintptr_t base, uintptr_t ssp) {
    return base >= bottom && base <= top - shadow_reservation_bytes && !(ssp & 7) &&
           ssp >= base + 4096 && ssp <= base + 4096 + shadow_stack_bytes;
}

bool unmap(Space& space, uintptr_t address, size_t bytes);
long protect_checked(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
bool protect(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
/** Copy a whole leased window through private resident RAM aliases. Thread
 * context, no faulting or waiting on VM locks. Returns EAGAIN before touching
 * any bytes if staged I/O is needed, or a filesystem admission error. */
long copy_resident(Space&, uintptr_t address, const vfs::ResidentIo&);
bool copy_from(Space& space, void* output, uintptr_t address, size_t bytes);
bool copy_to(Space& space, uintptr_t address, const void* input, size_t bytes);
enum class FaultResult {
    resolved,
    unmapped,
    protection,
    backing_eof,
    backing_allocation,
    allocation,
    retry
};
/// Typed page-fault outcome; checked copies continue to return failure to their caller.
FaultResult resolve_fault_result(Space& space, uintptr_t address, uint64_t error);
bool resolve_fault(Space& space, uintptr_t address, uint64_t error);
bool executable(Space& space, uintptr_t address);
bool load_word(Space& space, uintptr_t address, uint32_t& value);
/**
 * Process-context atomic release store, with topology/page leases and COW.
 * Requires four-byte alignment; never writes through a shadow-stack alias.
 */
bool store_word(Space& space, uintptr_t address, uint32_t value);
bool memory_self_test();            // Bootstrap maintenance thread, before user tasks exist.
void prepare_entry(Space& space);   // IF clear, publish before the CR3 load.
void finish_leave();                // IF clear, called after the idle/kernel CR3 has loaded.
void replace_current(Space& space); // IF clear, load a replacement root during exec.
}

#if TUNIX_SELF_TESTS
namespace kernel::user {
/**
 * Bootstrap test owner only, before any userspace threads exist. SIZE_MAX resets.
 */
void test_vm_allocations(size_t frames, size_t metadata);
}
#endif
