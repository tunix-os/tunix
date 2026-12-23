# Owned pages and residency

The VM's owned-page registry lives in `kernel/mm/owned_pages.cpp`. It separates
physical allocation/VM faults from reference counts, alias membership and resident
pins. Pressure-driven compression is a kernel VM backing tier, enabled by default;
it requires neither a synthetic block device nor disk swap. Private anonymous,
image/file COW and ordinary POSIX/SysV shared backing participate. Disk swap is
not implemented. See [runtime tuning](runtime-tuning.md) for policy controls.

## Physical extents and folios

An allocator shard owns every bit in each of its 2 MiB spans. Free lists
index the largest aligned run in a span, from one frame to 512. A change
updates the affected 64-frame words and relinks the span only on an order
change. Unconstrained allocations prefer a fragmented span on the local
shard before breaking a whole one. DMA bounds and unusual alignments still
use the constrained bitmap walker.

`memory::Folio` reserves an aligned extent without direct reclaim or a remote
cache drain. The owner can transfer a prefix, leaving rollback of the
unused suffix to the destructor. Each transferred frame has its own
lifetime. A contiguous physical allocation does not determine the page-table
leaf size. See [VM measurements](runtime-tuning.md#vm-measurements).

## Identities and aliases

Each owned page receives a monotonically allocated logical identity, independent
of its physical address. Fork shares the existing identity. COW creates a new
identity for diverging contents. IDs never recycle, including when the physical
allocator immediately reuses a freed frame. Canonical file-cache loans retain
cache identity instead; they do not enter the anonymous alias list.

A physical-address index locates resident descriptors. Each descriptor includes
one inline alias record; ordinary private pages require no separate alias
allocation. Additional aliases reserve fallible metadata before their PTE is
published. The VM retains its topology/page leases through publication. Removal
withdraws the PTE and completes the TLB shootdown before dropping alias/frame
ownership. Unpublished reservations are rolled back without touching old bytes.
Reference counts distinguish aliases from object ownership and transient pins.

The registry's short sharded spinlocks never cover allocation, VM lock acquisition,
backend access, shootdowns or final backing reclamation. Alias records contain
weak space identities: VM teardown removes them before freeing the space.
Ordinary private pages are classified as anonymous. Explicitly pageable shared
objects keep their own reference even with no mappings. Service/driver transport,
inert service backing, kernel infrastructure, DMA/MMIO, user helpers and CET
shadow stacks remain resident. A shared object defaults to wired; POSIX/SysV
creation opts into paging, rather than inferring safety from mapping flags.

Nonpresent entries distinguish owned backing from untouched zero-fill, PROT_NONE
and clean-image refault markers. They carry opaque internal descriptor locators.
Each token retains a logical page reference; its descriptor cannot recycle while
any token or operation still owns it. They are not physical frames or permission grants;
subsequent paging must validate backing lifetime and current VM permissions.

## Fallible fault preparation

Private zero-fill faults allocate/zero backing outside VM locks. Shared COW
faults retain the old readonly frame, prepare a private copy outside VM locks,
then revalidate the exact PTE identity as well as backing/generation. A concurrent
writer can replace a PTE without editing topology; stale preparations must retry
instead of overwriting that writer. Exclusive COW can still enable writes in place.

Checked transfers preflight absent/COW leaves before their copy lease. Atomic
user-word stores and futex acquisition retry preparation races after releasing
VM locks. Source fills retain their cache-domain/epoch rules. Shared-object first
fills also prepare outside VM and slot-domain locks, then revalidate the object's
extent generation as well as VM identity. Shrink/regrow cannot resurrect an old
prepared slot. Page-table metadata and eager trusted mappings remain nonreclaiming;
direct reclaim enters only through outer sleepable fault preparation.

## Wait and monitor residency

Every admitted futex/event subscription retains its original frame and owns a
VA-keyed residency reservation. Multiple words on the same page share one indexed
record, retaining the space until the last subscription retires. Fork starts with
an empty pin index. Residency belongs to the original space/VA and therefore
continues to protect a replacement page after private COW. Explicit unmap may
remove that VA; reuse remains conservatively pinned until old subscribers retire.

Frame pins retain old physical backing through wait/monitor retirement; they do
not authorize stale direct access. Private predicates resolve the current VA,
whereas shared keys retain their exact backing-offset semantics. Release runs
after wait/monitor unsubscription and drops frame/source references before the
space residency reservation. Short IRQ-masked word loads retain their existing
shootdown acknowledgement rule rather than sleeping to fault a page in.

## Userspace memory locks

`mlock`, `munlock`, `mlockall` and `munlockall` use ordinary VM ranges. Kernel,
device and service mappings and guard reservations have their own residency
rules. `RLIMIT_MEMLOCK` is a byte allowance for page-rounded virtual ranges, with
an 8 MiB soft and hard default. Repeated locks of the same virtual pages reuse
the charge. Limits follow the process across fork and exec. A new address space
starts unlocked, while threads sharing an address space see its same locks.

The kernel splits only at the range edges and charges new coverage before
population. Pending coverage excludes compression and pressure reclaim while
ordinary faults populate the pages outside the topology writer. Failed requests
return their new charge. Unmap releases the corresponding charge and ordinary
COW replacements retain the virtual lock.

Memory pressure can evict a file page whose storage layout remains valid.
A file edit can also change the layout while retaining a resident frame.
Ext2 and ext4 validate surviving sector mappings before adding backing.
Ext4, ext2 and FAT32 retain a resident partial page when changing EOF.
Whole pages beyond the new EOF lose their backing.

`MCL_FUTURE` charges new anonymous, file, shared and executable mappings, and
main-stack growth. Accessible extents populate before the mapping call returns.
`PROT_NONE` reservations consume budget and populate when accessible pages are
first used. Refused mappings return their charge and remove their provisional
extent. Failure to grow the locked stack follows normal stack-fault delivery.
Combined `MCL_CURRENT | MCL_FUTURE` closes new admission while preparing the
current set. Failure preserves the previous policy. `munlockall`, fork into a
new address space and exec clear the policy.

## Validation

The bootstrap `vm-owned` test checks identities across fork/COW and physical reuse,
alias-allocation failure rollback, split/coalesce/PROT_NONE/unmap and retained
private wait pins. Its enclosing VM test verifies exact physical-page recovery.
The native userspace/service suites exercise real faults, atomics, signals,
pthreads, fork/exec, shared resize, direct mappings and loader lifetimes. See
[runtime image validation](ports-validation.md) for the preceding cache work.

## Compressed-store foundation

`compression.cpp` first checks whether the page repeats a single 64-bit
word. It tests the prefix with general registers so ordinary pages can fail
quickly. The remaining scan uses an [XMM routine](x86-execution.md#interrupt-and-extended-state-ownership)
that stops at the first mismatching 128-byte group. A matching page needs
only the word in its handle. Restore fills the page with `REP STOSQ`.

Other pages use the pinned freestanding LZ4 block codec. Each operation
exclusively borrows a resident workspace. The codec uses general registers
and requires no allocation. The encoded result must meet the requested
savings after size-class rounding.

`compressed_store.cpp` owns eight lock-sharded packed pools. Pool selection is a
locality hint, not worker affinity. A stable 32-byte refcounted handle identifies
its current segment/slot; one metadata page packs 126 handles. Segments span up to
eight individually allocated physical pages in contiguous kernel VA. Segment
headers and ownership arrays share those pages with payloads. Packing geometry
accounts for their space rather than requesting contiguous physical allocations.

Compaction snapshots at most 32 partial segments per selection and moves one
object under the shard lock. Readers copy compressed bytes into caller Scratch
under the same lock, then decode outside it. Retained handles remain valid across
movement. Empty segments and metadata slabs leave the shard before their VM
allocations are freed. Allocation failures preserve previous contents and return
all unpublished backing/charges. Lowering the cap never discards stored data.

The budget charges all pool-owned physical frames, including handle slabs and
segment metadata. Encoded payload size is reported separately; global VM page
tables/allocator infrastructure are outside the pool's accounting. Segment
startup/fragmentation can temporarily exceed the nominal per-page savings, so
pressure policy must measure net recovered RAM rather than count codec successes.

The pool ceiling defaults to 25% of allocator-managed RAM and grows on demand.
The denominator excludes firmware holes/reservations, includes allocated usable
RAM and remains independent of current free memory. Runtime shrink preserves
existing contents. At 95% charge new automatic work pauses until usage drops below
80%; bounded sparse compaction runs at most once per second while paused.

`make test-compression` runs the actual store/codec under ASan/UBSan, checks both
directions against host liblz4, and exercises patterns, poor savings, limits,
OOM rollback, malformed decoding and real frame-releasing compaction.
`make test-compression-tsan` checks concurrent store/free and readers during
compaction. Bootstrap `vm-compression` tests use the real kernel VM allocator
and confirm zero retained pool backing after completion.

## Private pageout and restoration

Page isolation closes new aliases and resident pins, then visits batches of 32
pinned address spaces without allocating a process-sized snapshot. Alias removals
remain legal; cursor-visible nodes retire only when the operation finishes. No
page lock spans VM writer acquisition, codec work or allocation. Logical Ref
leases alone do not pin resident bytes; COW copies and wait predicates do.

Pageout withdraws every accessible alias, updates RSS and completes targeted TLB
shootdowns before compressing stable bytes. The descriptor survives physical
release and retains one compressed handle. A rejected operation keeps resident
RAM; withdrawn tokens can refault that copy without reconstructing stale PTE flags.
Restoration coalesces on descriptor phase, allocates a raw frame and borrows
the current CPU's workspace for one page decode outside VM locks. Every publication
rechecks the exact token and VM generation. Writable private aliases return COW,
including when peer aliases remain nonpresent. Fork shares tokens without decode.

Both initial dispatch and final prepared-source publication check for concurrent
pageout. Locator bits are classified before present/inactive flag tests in sparse
walkers. Combined alias/pin release captures the descriptor before residency can
change, avoiding a lookup through a retired PFN. Shared aliases return writable
shared PTEs, not COW. Shared resize closes new slot publication, restores/pins a
partial boundary before blocking space topology, then withdraws removed aliases.
Whole removed compressed pages need no decode. Private-file truncation retains
prepared boundary pins across revocation retries; codec work stays outside VM
writers, and complete beyond-EOF tokens retire without restoration.

`vm.compress.pool_bytes` changes future pool allocation admission; zero does not
discard existing entries. `vm.compress.reclaim_pages` requests one synchronous
scan outside the settings lock. Its readback is the last scan budget, not RAM
freed. `vm.compress.pageouts`, `vm.compress.restores` and `vm.compress.pool_used`
report completed transitions and charged pool backing; codec successes are not
net physical savings.

Bootstrap tests cover 300 aliases, cursor removal during isolation, token fork,
COW, permissions, pins, failed restoration, unmap/remap and coalesced faults.
The disk-installed `sdk-compression` fixture adds real CPL3 readers, repeated
forced sweeps, fork/child writes and full-byte validation. See [pressure tests](vm-compression-validation.md)
for the low-memory configuration and expected failure behavior.

## Pressure and failure policy

`compressed_pager.cpp` owns the unified pressure controller. One migratable worker
coordinates clean-cache eviction and idle scratch trimming; the existing cache
workers retain asynchronous I/O and dirty writeback. One encoder runs under
ordinary pressure. Below half the free-page reserve, the coordinator can wake
migratable helpers up to `vm.compress.workers`, which defaults to one and can
be raised to the number of online CPUs. Worker stacks and workspaces are
provisioned at boot so helpers can start under pressure without allocating.

`vm.cache_free_pages` is the common pressure floor, with 50% recovery hysteresis.
Only pressure triggers anonymous aging: accessed aliases get second chances and
two elapsed age windows protect young pages. Rapid refaults extend protection up
to nine times that interval. Poor savings back off five seconds by default;
resource failures back off 100 ms. Scan/page budgets and elapsed-time checkpoints
bound each turn; one large alias transaction can outlast a checkpoint.

One resident decode page and one raw reserve slot per online CPU support
concurrent refaults. Only the bounded snapshot and decode disable preemption.
The controller replenishes used
reserves only with free headroom. Outer private/shared/COW fault preparation can
attempt bounded anonymous-only direct reclaim; it performs no filesystem I/O and
never recurses from the low-level allocator. First-touch, restore and source-fill
preparation share a small pre-allocation floor, preserving space for packed-store
and executable/cache faults. Immutable source allocation retries are bounded and
require proven reclaim progress; mutable sources release their domains first. Direct progress compares free frames, not codec
successes. Pressure, pins, poor ratios or a full pool can still exhaust RAM.

A failed restore retains its encoded source. Exhausted anonymous allocation kills
the faulting process with SIGKILL and logs its PID/address; there is no global
victim-ranking daemon. Source I/O/EOF faults retain SIGBUS semantics; source ENOMEM is an allocation
failure. Checked-copy callers retain their fallible-copy contract. This does not guarantee
recovery when all RAM is wired or every encoded page needs an unavailable frame.
Runtime disabling stops new automatic/direct compression; restoration remains
enabled for stored pages and can still fail if no resident frame is available. Root force sweeps are an explicit diagnostic override.

## Accounting and qualification

Pool counters separate charged physical RAM, segment/slab metadata, encoded
payload and logical compressed contents. `net_bytes` clamps logical minus charged
bytes at zero: warmup/fragmentation can cost RAM before enough pages are packed.
It excludes pre-existing owned-page descriptors and global allocator/page tables.
Timing counters distinguish worker wall time from sampled worker CPU time;
restore maxima include scheduling and workspace waits.

Process query v4 reports `paged_bytes`, the number of nonpresent owned aliases.
These may share one compressed page, or already have resident backing in a peer;
they are not unique pool RAM. Older query layouts are unchanged. `top` shows
PAGED-KiB alongside RSS and a separately sampled global pool summary.

`make test-compression-pressure` runs a disk-installed 300-MiB mixed LZ4 and
incompressible working set in a 256-MiB VM, verifies every word, then checks child
OOM/retirement with pool admission disabled. It exercises production faults,
controller/direct progress and process accounting, not a mock swap device.

The initial design takes inspiration from Linux's
[zswap](https://docs.kernel.org/admin-guide/mm/zswap.html),
[zsmalloc](https://docs.kernel.org/mm/zsmalloc.html) and
[generational aging](https://docs.kernel.org/admin-guide/mm/multigen_lru.html).
Tunix uses a direct VM backing tier rather than a compressed block device. A
future disk tier or colder codec must preserve logical identities, resident
pins and the same alias-withdrawal/restoration contracts.

## User page-table leaves

A 2 MiB leaf covers 512 aligned, contiguous 4 KiB frames with identical
permissions, cache type and protection key. Both KPTI roots share that entry.
The topology writer deposits the ordinary PTE table in the address space.
This preserves every subpage owner, makes a split allocation-free and lets
checked copies use the same aliases for both page sizes.

| Operation | Lifetime rule |
| --- | --- |
| Promote | Verify all frames and flags, publish the equivalent large translation, then invalidate prior small translations. |
| Edit a subrange, break private sharing or reclaim | Restore the deposited table and invalidate the large translation before a subpage can diverge. Conservatively account for accessed and dirty bits. |
| Futex or optimistic fault lookup | Walk the hardware hierarchy directly. A software deposit needs a topology lease. |
| Destroy | Only the last owner can restore an inactive root without a shootdown. |

`vm.thp.promotions` and `vm.thp.splits` count size changes during the life
of an address space. Teardown of an inactive root does not count as a split.

## Transparent anonymous memory

Ordinary anonymous allocations can start on 2 MiB boundaries. The first
sparse store stays small. Consecutive touches can fund a small contiguous
folio at the next aligned boundary, then an entire large leaf.

| Source | Eligible range |
| --- | --- |
| Heap and private anonymous memory | Complete aligned runs of the configured size. A 512 KiB mapping can use the default 64 KiB batches. |
| Writable ELF data | Full pages of BSS after the final byte supplied by the executable or shared library. Image admission, leases and replacement restrictions still apply. |
| Pageable shared memory | Runs within the object, aligned in both the mapping and the object. See [shared memory](shared-memory.md). |
| Regular files | Existing contiguous cache pages in eligible mappings. See [file translations](vm-cache.md#large-file-translations). |

### Ownership during a large fault

| Phase | Responsibility |
| --- | --- |
| Prepare | Reserve the whole charge. Allocate all logical descriptors before inserting any of them into the physical index. A failed preparation returns the charge and the contiguous run. |
| Register | Take one timestamp and reserve consecutive identities. Each descriptor keeps its own identity. Group index updates by shard, then splice the private list into the workload's reclaim ring if applicable. |
| Publish | Recheck the mapping under the topology writer. Hand each reference to its new PTE or object slot. A concurrent shared fault can win individual slots. |
| Retire | Release unused references and the temporary pointer array. Each published page keeps its own COW, pin and compression lifetime. |

Admission checks the free-memory reserve before speculation.
If the allocator cannot fund a 2 MiB extent it tries the configured small
folio containing the fault. Each attempt returns its tentative charges
before the next one. A concurrent mapping change goes straight back to
normal fault handling. Base pages remain available even when both larger
sizes are disabled or unavailable.

Fork shares a read-only PMD where possible. A write splits just that
address space's leaf before resolving ordinary COW. The page daemon can
promote fully populated spans discovered during faults. Its weak per-space
queue coalesces adjacent work and is unlinked during teardown. It skips
compaction under pressure. Relocation accepts only private, exclusive
pages without live wait or content pins. A synchronous shootdown stops
writers before copying. Wired service buffers, JIT, CET, hardware memory,
file-supplied image bytes, executable pages and locked ranges stay outside
this path.

### Choosing resident memory behavior

`madvise` accepts a page-aligned address and rounds the byte count up. It
returns -1 and sets errno on failure. An inaccessible mapping or one owned by
a device, service, loader transition or JIT cannot silently gain access.
`posix_madvise` returns an error number and keeps private contents intact,
including for `POSIX_MADV_DONTNEED`.

| Native request | Behavior |
| --- | --- |
| `NORMAL`, `SEQUENTIAL`, `RANDOM` | Restore ordinary file prediction, request sequential prefetch or suppress fault-around. |
| `WILLNEED` | Request asynchronous prefetch from the file owner, when supported. |
| `POPULATE_READ`, `POPULATE_WRITE` | Exercise ordinary access checks and faults, including write COW. Earlier successes survive a later fault. |
| `FREE` | Make private anonymous contents discardable. A subsequent store cancels the hint for that page, including checked kernel copies. |
| `DONTNEED` | Drop this mapping's resident aliases or compressed references. Private anonymous bytes refault as zero. File and shared mappings return to backing contents. |
| `COLD`, `PAGEOUT` | Clear access history or attempt targeted compression. The filesystem retains responsibility for file writeback. Locked ranges reject discard and pageout. |
| `DONTFORK`, `DOFORK` | Exclude or include the range in subsequent children. |
| `WIPEONFORK`, `KEEPONFORK` | Inherit private anonymous ranges empty or return to normal COW. Wiping also covers nonresident bytes. |
| `HUGEPAGE`, `NOHUGEPAGE` | Encourage large first touches and promotion or split and exclude the range. |
| `COLLAPSE` | Try synchronous promotion of complete aligned spans containing resident bytes. Private gaps can receive zero pages. File and shared pages must already be contiguous. See [file translations](vm-cache.md#large-file-translations). |

`PR_SET_THP_DISABLE` with 1 disables future promotions, including explicit
collapse. With flag `PR_THP_DISABLE_EXCEPT_ADVISED`, explicit advice remains
available. Zero returns to system policy. `PR_GET_THP_DISABLE` reads this
state, which survives fork and exec. An existing mapping keeps its page size
until an operation needs to split it.

### Fragmentation and pressure

A large allocation miss can request work from the page daemon. A rotating
cursor looks for lightly occupied spans of ordinary RAM. Each candidate
leaves all allocation paths until evacuation ends. Movable pages retain
their logical descriptors across relocation. A competing pin or unmap can
stop a pass. Independently completed moves remain valid and free counts
are rebuilt from the live bitmap on reopening.

This work has a per-turn scan and migration budget. Interactive faults take
the base-page fallback by default. Under pressure, aging can discard
anonymous zero subpages after translation withdrawal even when adjacent
pages contain data. See [runtime tuning](runtime-tuning.md) for policy and
measurement controls.
