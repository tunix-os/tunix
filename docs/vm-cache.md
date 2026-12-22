# VM and filesystem cache

The kernel cache owns coherent file pages, physical metadata, range I/O and
writeback. Ext2 and ext4 reserve canonical pages before publication. Ext4
also owns a [journal](ext4.md) when present. FAT32 shares page ownership and
range I/O while retaining synchronous structural edits.

For persistence see [filesystem synchronization](filesystem-sync.md). For
experiments use [storage measurements](storage-benchmark.md) and the
[runtime controls](runtime-tuning.md).

## Identity and authority

A cache Object is a counted backing incarnation, not an inode number or pathname.
Its address cannot be reused while indexed entries, callers or asynchronous work
hold references. The context owns all mount/device lifetime needed by callbacks.
Two aliases of one backing must obtain the same Object. Namespace views, open
files and capabilities determine access independently; a cache hit grants none.

The disk adapter publishes one physical Object per registered device. Metadata
and nonresident file data use that object. Each ext2/ext4/FAT32 regular inode also owns
a stable file Object keyed by logical 4-KiB page. A resident file page takes sole
ownership of its allocated 512-byte disk slices. Partition reads/writes route
those slices to the file page; physical writeback masks them out. Stale physical
bytes are never returned or written through the normal partition adapter.

Ownership transitions share a per-filesystem sleeping domain gate. Fill drains
pending physical data before installing masks. Retirement revokes cache-backed
PTEs, completes shootdowns, flushes dirty file data, invalidates physical aliases,
then returns slices to physical ownership. Recorded extents let file writeback
submit sector-aligned I/O without recursively entering the filesystem. Sparse
holes have no disk extent; shared write faults allocate them before granting a
writable PTE. Extent validation rejects logical/physical overlap and overflow.
Filesystem blocks must be at least the device logical sector size: ext2 and ext4 1/2-KiB
blocks remain valid on 512e, but not on 4Kn. Read-only sources retain frozen media
leases, so their clean physical copies cannot diverge through another writer.

## Page state and ordering

An indexed entry pins its Object. Admission pins the entry before releasing the
index lock; its contents mutex serializes fill and access. An uninitialized entry
is not readable. A successful fill publishes initialized bytes; failed fills
release the caller's pin and can be retried. Concurrent misses converge on one
indexed entry. A lease never escapes to userspace or authorizes device DMA.

A writable lease marks dirty and advances its version before exposing bytes.
Writeback pins the page and snapshots that version. Qualified device backends
can clean a matching version after write completion and ticket retirement, before
persistence. A newer version survives an older completion. Explicit synchronization
still fences the device, including when no dirty pages remain.
Non-EAGAIN write/fence failures poison the backing and retain its pages. Failed
reads do not poison the medium. No timeout or peer death proves DMA retirement.

After invalidation, unpinned descriptors with a backing frame join a reusable
list. The next cache miss can use that RAM immediately. Repeated scans of
short-lived files therefore consume space in proportion to the live working
set. Pressure reclaim can also return these frames to the physical allocator.

Only clean, unpinned, nonfailed entries may be directly replaced or reclaimed. Anonymous
memory, shared-memory objects, service mappings and MMIO are not candidates for
this file-cache reclaim. Managed file entries bypass generic victim selection. The owner callback runs
outside cache locks and retires mappings before invalidating residency.

The index lock protects identity, admission and pins only. Backend I/O, allocation,
reference destruction and page release must happen outside it. Contents leases
must be dropped before acquiring another page, flushing, reclaiming or entering
other topology locks. Generic buffered reads copy into caller-owned kernel buffers;
callers must release leases before faultable userspace copyout. Multi-page reads
may copy a prefix before failure; parsers publish only after complete success.

Exclusive media claims and frozen read epochs serialize with writeback. Transition
preflight checks every entry before invalidating anything; stale epochs fail.
A freeze is distinct from a read-only permission. Final backing destruction and
filesystem teardown remain sleepable operations outside VM and cache locks.

`Lease::pin_frame` transfers a dynamically allocated data frame's resident pin
without retaining its contents lock. `FramePin` is move-only and its destructor
only returns the index pin; it never invokes a filesystem callback. It grants no
write or mapping authority. A VM adapter must revoke translations before releasing
its final pin, and separately coordinate writable PTEs with dirty writeback.

`invalidate` preflights a complete page interval before removing clean aliases.
Any pinned/dirty/failed state refuses retirement without partial invalidation.
Callers exclude new accesses and drain speculation first; reference destruction
happens after cache locks are dropped. The API does not supply sub-page ownership
or mapped-page shootdown automatically.

## Common mapped-cache reclaim

`cache::Object::mappings` is the shared VM membership/epoch boundary for ordinary
file pages and immutable executable sources. A per-object AVL index locates
counted address-space memberships; each membership owns its space-local region
list. The region's backing retains the file/image and cache incarnation. Region
splits reserve references before publication; rollback drops only those references.
No allocation or VM lock acquisition runs under the membership spinlock.

A revocation gate closes new-space admission and image-fault publication. Reclaim
visits ordered batches of up to 32 pinned spaces and uses file/segment offset
intersection to restrict its PTE walks. Cached frames stay pinned through the
complete shootdown. Clean image mappings use nonresident refault markers; private
COW bytes are preserved. The cache owner still performs alias/layout retirement
and invalidation under its own backend admission. This keeps filesystem layout
work separate from common VM revocation.

Image fills release backend/domain ownership before VM publication, then check
the cache epoch under the short membership lock. Stale preparations drop their
loans and retry; a fill cannot republish during revocation. Canonical filesystem
owners already retain their domain through invalidation. Immutable unmanaged
owners instead retain the revocation gate through invalidation. Neither protocol
runs backend work while holding VM topology.

Aged image reclaim clears PTE accessed bits with a shootdown and grants hot aliases
another pass. Kernel copies count as accesses too. Temporary cached futex pins
retain both the frame and its original backing through unsubscription, so a valid
wait predicate remains resident during opportunistic reclaim. Ordinary unmap,
source errors and mandatory retirement retain their explicit failure semantics.
[Runtime image loading](runtime-loader.md#reclaim-and-refault) describes remaining
private-page limits and qualification. No swap or anonymous-page eviction is
introduced by this mechanism.

## File mappings and lock order

Regular ext2/ext4/FAT32 descriptors support MAP_SHARED and MAP_PRIVATE. Both require
readable descriptions and READ/MAP_READ rights. Shared writable admission also
requires a writable description, WRITE/MAP_WRITE rights and a writable original
attachment. Private COW writes require no disk-write authority. The permission ceiling survives mprotect, fork and descriptor close.

Regular
file mappings are nonexecutable in this stage: mutable shared aliases cannot
back executable translations. Ext2 and ext4 executables retain an immutable inode image lease and read canonical
source pages on demand. ELF headers and CET properties use bounded fallible reads;
VM faults prepare/pin complete canonical executable pages outside topology locks
and revalidate before installation; writable image pages use private COW. Partial
segment pages and BSS use private zero-padded backing.

Embedded authenticated services retain exact boot-image
identity. O_IMAGE descriptors and backends without image leases retain copied
snapshots. W^X remains enforced.

Mapping ownership pins the open description, inode and
mount until a sleepable reaper drops the final backing reference.

File faults capture backing/offset/generation under VM locks, prepare cache data
outside those locks, then revalidate before installation. Shared write faults
reserve mutation authority, allocate holes and clear privilege bits before dirty
admission and writable-PTE publication. Writeback first write-protects shared
aliases and waits for shootdowns. The next store must fault and mark dirty again;
no dirty-bit sampling race can silently lose an already writable alias.

Ext2 and ext4 lock order is whole-call inode write reservation (writers), filesystem
lifecycle lease, inode data lease, ascending allocation-group leases, then cache
domain/publication and page locks. Read faults do not acquire the write reservation.
Structural operations and mapped-write admission take the lifecycle writer;
regular buffered writes use readers and independent operation workspaces.

FAT32
retains mutation reservation, domain, then filesystem I/O ordering. Backend fills
run outside VM locks; checked user copies run outside backend/lifecycle leases. Reverse-map publication uses
a short membership lock; retirement snapshots space pins before taking topology.
Fork retries outside topology when retirement closes new-space publication.
Splits in an already pinned space reserve membership capacity before commit.

### Buffered and mapped writers

Each source tracks the interval that can contain writable shared PTEs.
Write faults expand that interval under exclusive domain admission before
installing PTEs. A fork can inherit an alias in the same interval.

| Operation | Protection required |
| --- | --- |
| Resident overwrite | Protect aliases intersecting the pages being replaced. Writes outside the interval skip the reverse-map walk. |
| Writeback and layout changes | Withdraw the writers needed for the snapshot or layout change, including fork aliases. |
| Partial withdrawal | Shrink an edge after the TLB acknowledgments arrive. Keep a conservative interval over any hole in the middle. |
| Failed withdrawal | Retain the interval and abandon the edit or snapshot. |

### Truncation and reclaim

Truncate withdraws cached aliases before block reuse. Complete pages beyond EOF
are removed even from private COW mappings and later accesses deliver SIGBUS.
Private prefixes survive; partial-page tails are zeroed without modifying a fork
sibling's private frame. OOM during private tail copying can return ENOMEM after
the backend size change, just as backend truncation can report partial progress.

Regrowth refaults from the current inode rather than resurrecting freed data.
Reclaim leaves private anonymous COW frames alone. Executable source leases exclude
writers through the final backing release, including after unlink and fork.
A failed source read cannot publish a partially initialized executable frame.
Executable frames are private translations, not mutable shared-file aliases.

`msync(MS_SYNC)` flushes the owning filesystem domain and reports errors.
MS_ASYNC currently completes synchronously; MS_INVALIDATE is accepted with either
mode because aliases already share canonical bytes. munmap is not an fsync.
File and image reverse-map membership grows with allocated region and per-space
metadata. Retirement visits spaces in bounded batches. Each filesystem can
use available RAM under the shared cache policy.

Eviction selects the oldest
eligible resident. Exclusive alias retirement and coarse sync scope remain
deliberate limits.
Contiguous logical reads use bounded demand warming; regular ext2 and ext4 writes use
concurrent inode/group sessions as described below.
Shared file-backed futex keys are rejected; process-private futexes remain usable.
Inode-keyed shared wait subscriptions and truncate cancellation are separate work.

## Descriptor storage, replacement and pressure

The boot pool has 128 stable descriptors and eight prepaid metadata buffers.
A sparse two-level directory supplies stable 128-entry chunks as residency grows.
The directory is sized from installed RAM. Growth allocates descriptors before
publishing capacity. Shrink fences new admissions out of the tail, checks it in
bounded slices, and releases empty trailing chunks. A contents waiter, mapping,
or I/O pin keeps its slot alive. Payload frames can be returned independently.

The design draws on the Linux [XArray](https://github.com/torvalds/linux/blob/v6.12/lib/xarray.c)
and [file cache](https://github.com/torvalds/linux/blob/v6.12/mm/filemap.c).
Tunix keeps 4 KiB as the unit of identity, dirty tracking and reclamation.
Cold fills and overwrite batches try naturally aligned physical folios up
to the smaller of `vm.cache_folio_order` and the current I/O window. A miss
falls back to independent frames. Writeback keeps the original sector masks,
range coalescing and per-page completion even when a batch is contiguous.

### Large file translations

An aligned read fault on an advised regular file can request a 2 MiB
reservation. Memory and cache headroom must already be available. The
inode lease stabilizes the layout while ordinary demand windows publish
the data. A competing fill or a short speculative read can end the run
early. Completed windows remain usable and the allocator recovers unused
backing immediately.

| Operation | Granularity |
| --- | --- |
| Read-only shared or private COW mapping | Install individual cache pins and collapse a fully contiguous span with uniform permissions into one large translation. |
| Shared writable mapping | Keep base-page faults for dirty admission, including when another mapping reads via a large translation. |
| Private write, truncate, eviction or protection change | Restore the deposited page table before changing individual mappings. The unchanged pages keep their existing owners. |
| Explicit `MADV_COLLAPSE` | Reuse already contiguous cache pages. A fragmented span remains intact and returns `EBUSY`. |

Remote pagers, executable mappings and locked pages keep ordinary file
faults. See [runtime controls](runtime-tuning.md) for opt-in sequential
detection and counters.

### Ownership indexes

| Index | Ownership and lifetime |
| --- | --- |
| Logical residency | An object has a sparse radix index striped across shards. Adjacent pages share a leaf. A single page needs no branch. Compressed paths let an insertion split at most one branch. |
| Physical ownership | A sector mask describes each 4 KiB page. Contiguous pages need one ownership record. Fragmented layouts allocate extra records on demand. |
| VM mappings | A file page embeds the VM page header. The first mapping supplies a cache pin. The final release removes the frame index entry before returning that pin. |
| Replacement | A dense clock indexes candidates that the cache can retire directly. Managed file pages stay with their owner, which must revoke aliases first. The metadata clock need not walk all those file pages to reclaim one buffer. |

Resident hits and pin returns lock only the relevant shard. Membership
changes take the coordinator and affected shards in order. Clock selection
yields IRQ exclusion between scan slices. No I/O or final object release runs
under those locks.

| Batch | Work shared across pages | Exit condition |
| --- | --- | --- |
| `FrameBatch` | Acquire frames for a run of cache misses. | Transfer only the frames claimed by new entries and return the rest. |
| `ResidentBatch` | Pin a resident range and lock contents in order. | Release all contents locks before returning index pins. Never fault on user memory under the lease. |
| `ReadBatch` | Reserve destinations and submit a detached fill. | Revalidate each destination before publishing. A later writer or competing fill keeps its bytes. |
| `WritebackBatch` | Snapshot dirty pages and group adjacent I/O. | Retire after completion. Only matching versions become clean. |

Repeated hits promote pages to hot state. Replacement first clears reference
bits, then demotes hot pages, and finally selects cold unpinned pages. Managed
owners use the same aging test before coherent retirement. A 4096-slot lossy
refault history records numeric backing incarnations and page numbers, never
owning references or dereferenceable stale pointers. Reinstantiated objects have
new identities. Counters measure observed refaults, not an exact working-set size.

Demand growth starts before disk-root admission, after fixed-pool bootstrap
tests. The cache can use spare RAM above the configured free-page reserve. The
writeback worker samples demand every 10 ms and provisions additional slots
as the current pool fills. A demand miss can initiate the same growth if it outruns the worker.

Descriptor count alone cannot establish available memory. Empty slots still
need frames. At admission the cache counts all backed frames, including
metadata and pending fills. Above the free-page reserve it can allocate
more. At the reserve a domain with a full demand window must recycle a
frame or retire cold aliases. This leaves headroom for checkpoint I/O and
lets a new domain start making progress.

Independent global and per-mount caps are optional.
Dirty writeback watermarks limit outstanding work independently of clean cache
residency. Under pressure the VM daemon rotates through cache pages and metadata
before or alongside anonymous compression. A stalled fault can request an
urgent sweep and wait briefly for progress. Pins, dirty and failed writes retain
their usual lifetime guarantees.

### Metadata caches

Ext2, ext4 and FAT32 cache canonical names in mount-local shards indexed by parent
identity and name hash. Positive hits acquire a dentry reference in the shard;
collisions compare full names. A definitive ENOENT can populate a separate,
demand-allocated negative index with a RAM-proportional ceiling per shard.
Entries hold the spelling and parent epoch. A directory edit invalidates its
misses, while interning or pruning an existing positive dentry preserves them.

The pressure worker drops negative entries before scanning positive names
and inodes. When free RAM falls below `vm.cache_free_pages`, allocating
threads help with local scans. This lets a burst of creates recycle idle
entries before the worker runs again. The local pass preserves negative
lookup hints, skips contended mounts and retains active or dirty objects.

The ext2/ext4 backend scans a linear directory one block at a time under shared lifecycle and
file-domain admission. A positive disk lookup retains lifecycle admission through
inode loading and publication under the exclusive domain. Concurrent cold lookups for the same spelling coalesce at
a fill mutex and recheck the result. FAT alternate spellings go through the
filesystem decoder. Every walk still evaluates mount and search permissions.

Per-inode data and cache-publication locks use four cache-line-separated reader
counters. Mount and topology locks retain a separate counter per CPU. A reader
returns its acquisition token after migration in either configuration.

A mount-local ordered inode index serves cache interning. FAT32 uses the same
index for persistent slot identities across cache eviction. A separate list
supports linear teardown and a rotating scan of retained inodes.

Foreground writeback rotates through a per-mount queue of dirty inodes and
alternates them with dirty physical metadata. First dirtying enrolls an inode;
cleaning its last page removes it under the cache index lock.

The VM daemon selects mounts round-robin and tries their lifecycle and cache
gates. Each pass visits at most 64 names and 64 inode candidates. Pinned names
rotate to the back of the scan. Inodes with mappings, dirty pages, outstanding
I/O or resident data remain until those owners retire. Final references are
dropped outside backend locks. Optional per-mount thresholds force sweeps on
miss/create for repeatable pressure testing.

Writable FAT32 keeps a separate compact directory-slot-to-inode-number ledger.
Rename moves the slot key, reclaim preserves the visible inode number, and
unlink removes the record without recycling its number. The ledger is bounded
to 65536 linked identities and released at final mount destruction. Metadata
reclamation does not turn an inode number into authority or reconnect old paths.

### Shared ext2 and ext4 reads

`vm.parallel_reads=1` keeps resident regular-file reads under the inode
lease and cache-entry contents lock. Executable faults can pin an immutable
resident directly. Cold readers coalesce on an inode/range lane, resolve a
bounded layout under the mount gate, then release that gate before data I/O.
The lifecycle and inode leases exclude block reuse. Publication rechecks the
layout generation, available capacity and existing canonical owners. A pending
read-ahead window, dirty physical alias or capacity refusal uses the coherent
domain-serialized fill.

A buffered reader can lend its private transfer area to cold I/O. When
both disk and destination spans are contiguous and fit one device request,
the block adapter can submit that range without gathering it first. Only
the revalidated, published prefix counts as a completed read. Overlapping
fills, partial reads and mapping faults retain the coherent fallback.

Parallel file data fills and single-page physical cache misses use ordinary
block queue slots. Directory and inode reads can run concurrently, including
while executable faults occupy the same device. Sending every cold lookup
to the prepaid slots would turn a burst of lookups into apparent disk errors.

If the driver refuses an ordinary single-page read for lack of staging or a
free slot, the cache tries prepaid storage under the backing's reader mutex.
It holds that mutex until the ticket retires. Serialized file fills use the
same mutex for progress. A reader borrowing a private gather buffer can overlap
them using ordinary slots only. No path retries an accepted ticket.
Mapping publication coordinates with revocation through the domain and VM
generations. User copies run after backend admission is released. FAT32 still
serializes its mutable chain hints and allocation edits.

`vm.domain_profile=1` accumulates contended exclusive `Domain::lock` acquisition
time; direct gate users are not included. `vm.domain_read_peak` records the
maximum simultaneous shared owners of one domain, not total readers across all
mounts. These observations do not grant new synchronization authority. Shared
readers can interleave competing eviction streams when their combined working
set exceeds residency; compare against `vm.parallel_reads=0` and record cache
budgets before attributing a timing change to lock contention.

Partition views use generic physical reads for unowned slices; regular buffered
file reads use the same canonical pages as user mappings.
Kernel tests cover same-page concurrent fill, exact cross-page reads, dynamic
frame return, budget refusal, allocation OOM, multi-batch fences and the existing
stale-epoch/dirty-version/failure-retention cases. Live filesystem tests cover mapped coherence, COW, fork, EOF, truncate, retained
open descriptions, bounded reclaim and concurrent writeback. Buffered overwrite
writeback is described below.

## Range I/O and speculative reads

A cache object advertises separate read and write batch sizes. Missing
pages in a buffered read form contiguous runs. Already resident pages break
the run. Writeback sorts pinned pages by backing offset before merging them.
There is no merging across devices, media epochs or durability fences.

Internal range operations lock contents in increasing backing-page order; public
leases still must not nest. Each callback retains its buffers and layout admission
through completion. Both physical-cache and canonical-file adapters use the same
completion-driven block window.

| Step | How the window adapts |
| --- | --- |
| Plan | Merge adjacent disk spans within the transfer limit. Count resulting commands, including splits at the device's maximum transfer size. |
| Size | Limit concurrency to useful commands and the advertised queue depth. If depth is unknown, start with four slots. A specific `vm.read_inflight` or `vm.write_inflight` overrides automatic depth. |
| Allocate | Keep four inline slots. Allocate more only if needed. An allocation failure reduces concurrency to four without dropping work. |
| Run | Refill slots after individual completions. Keep the layout and every submitted buffer alive through retirement. |

A captured device activity sequence prevents lost wakeups; adapters without
activity support retain a blocking completion fallback.

Cache batch size is independent of one device command. Readahead and canonical
fills cover up to 64 pages, while writeback groups up to 128 adjacent logical
pages. The physical adapter preserves canonical sector masks, including partial
physical-page ownership. Commands respect device geometry. Scattered
requests also fit the prepaid gather/scatter buffer (up to 256 KiB for
NVMe and 64 KiB for AHCI). A driver that borrows an immutable write image
can take a larger contiguous run. Both the sector range and the bytes
inside that one image must be adjacent.
AHCI remains non-NCQ; the common window does not invent hardware concurrency there.

Bulk reads and writes use ordinary credits. When a window is entirely refused,
the helper may borrow one prepaid progress credit; accepted requests are never
replayed. Drivers keep two reserved 64-KiB staging slots per AHCI port or NVMe
namespace/queue.
Larger ordinary requests split into reserved-size unsubmitted spans on refusal.
An error stops new admission and drains every accepted ticket.

Unknown retirement poisons and retains the media owner. Callback completion
can clean matching dirty versions. Explicit synchronization still issues
the device fence. The callback retains the layout and buffers until all
asynchronous I/O completes.

### Readahead and range advice

Sequential reads grow an object-relative speculative window from 1 to 64 pages
(`vm.readahead_pages`, default 64). Regular files predict logical inode offsets,
independently of other files and physical fragmentation; physical metadata readers
retain their own predictor. Nonsequential full-page reads reset the stream, small
probes leave it intact, and EOF clips each window.

One event-woken worker consumes
a 16-job queue with at most one queued window per object. Object pins retain the
source context. Low-residency admission may drop speculation; demand reads still
make progress. Completed bytes populate canonical frames directly, but driver
DMA staging and gather/scatter copies remain; this is not zero-copy DMA.

| Advice | Effect on ext2 and ext4 buffered reads |
| --- | --- |
| Sequential | Record on the open-file description. Sequential reads may start a speculative window immediately. |
| Random | Record on the open-file description. Skip speculation while retaining batched demand fills. |
| `WILLNEED` | Requires read authority. Submit one best-effort window to the generation-checked worker. |
| `DONTNEED`, `NOREUSE` | Preserve normal cache aging. |

`posix_madvise` validates the entire mapped range. For readable file mappings,
`POSIX_MADV_WILLNEED` uses the same worker without retaining the VM topology
lock. Other memory hints preserve fault and reclaim policy, including private
dirty contents.

Queued logical reads carry a mapping generation. The worker tries filesystem
lifecycle/inode admission and the domain gate without waiting, then rechecks
generation and EOF. Active reads hold that proof until all accepted requests
retire. Mapping changes cancel queued jobs and advance the generation; a job
already selected but not admitted cannot use the old layout. Cancellation does
not cancel device DMA. Physical-view retirement still drains active physical
speculation before releasing its media lease.

All range layouts validate before I/O, and aliases publish only after the whole
fill succeeds. Failed fills remain uninitialized and retryable. Demand warming
makes room before taking range contents locks. Predicted windows can
recycle retained frames or make room for one window of clean, unmapped
pages. The aging walk is bounded for speculation. A competing reservation
can still cause the prediction to be dropped. Workers never evict or wait
for filesystem admission. Dynamic budgets and shared resident-read admission do not imply
multiple hardware queues or parallel filesystem fills.

## Dirty admission and publication

`begin_publication` reserves a conservative page bound before a prepared edit
publishes bytes. It may perform a bounded completion batch and make one bounded
attempt at another backing's progress. A filesystem domain rotates its inode and
physical owners when further progress is needed. Admission limits one backing to
`min(vm.dirty_percent * cache_budget / 100, vm.dirty_device_pages)` and global dirty
pages plus outstanding reservations to three quarters of the cache budget. Oversized edits return E2BIG; persistent pressure returns EAGAIN.
Both are before publication. These are dirty-budget reservations, not prepaid
cache frames or entry pins; subsequent allocation can still fail. Failed/uncertain
backing remains charged and cannot
be silently dropped to satisfy another writer. Dirty counts and reservations are
maintained under the index lock; admission does not scan every cache descriptor.
Managed inode dirties are separately charged to their physical parent for
filesystem-wide admission, without misclassifying them as physical-cache dirties.

A successful admission holds the Object's publication mutex. The caller must
stay within its reserved bound and pair it with `end_publication`, including on
failure. Callers hold no page lease, VM/index lock, or lock required by the block
backend while admitting or synchronizing. The paired gate excludes both explicit
and background writeback until the complete prepared edit is visible. Drop it
before calling `flush`. Background selection skips busy publication gates and
completes at most `vm.writeback_pages` (1--128) pages per step; explicit
synchronization visits all dirty batches and fences. Completion-only backends do
not fence background or pressure batches. Selection rotates through backing candidates. This is bounded
background progress, not an unbounded per-device drain or a journal.

The [ext4 journal](ext4.md) holds new metadata privately and coordinates
data ordering with the file domain. A clean data cache alone does not
establish that its transaction has committed.

Ext2 and FAT32 bracket staged publication through the optional paired
`partition::Writer` callbacks. Default ext2 buffers both data and structural
metadata; explicit synchronization drains their dependencies. FAT32 and synchronous
ext2 retain the earlier ordering: structural edits retire pending overwrite data,
then fence new allocation bytes before reachability metadata. Filesystem-specific
ordering and `FS_SYNC=1` are in [writable filesystems](writable-filesystems.md).
Their existing mutators cannot
roll back all prepared in-memory state after publication begins, so an admission
or I/O failure at that point fails the mount closed. The ext2 clean-state marker
remains a separate final synchronous write.

Each writeback snapshot retains pins and dirty versions through device completion.
Qualified backends retire tickets before cleaning matching versions; explicit
synchronization additionally fences. Other backends retain the earlier fenced
completion contract. Concurrent newer writes survive. Sticky
backing errors propagate through explicit sync/close and retain uncertain pages
and media ownership. EAGAIN alone means no request publication and may be retried.
No change grants crash atomicity to these non-journaled filesystems.

The diagnostic counters distinguish page-fill/write attempts from backend range
request attempts, queued/completed readahead windows, completed writeback batches
and dirty-throttle attempts. A request attempt can fail before device submission;
a completed speculative window can include existing cached pages. These are
kernel diagnostics, not a userspace observation ABI.

## Buffered filesystem integration

A full aligned physical-page `store` initializes the canonical page directly;
it does not read bytes that will immediately be overwritten. Partial stores
retain neighboring bytes. New ext2 blocks are initialized in private staging
without a backing read. There is still only one mutable resident copy.

VFS reads use bounded transient 64-KiB copy buffers, falling back to stack-page
reads if allocation fails. Ext2 maps adjacent filesystem blocks into one backend
read, including holes; FAT coalesces adjacent clusters. These buffers are temporary
copy staging, not an independently writable inode cache. Ext2 uses bounded private
operation workspaces and per-inode admission; FAT32 retains its serialized mount
workspace. User-copy failure
before a batch publishes leaves that batch untouched; prior batches may survive.
Executable snapshot leases, ACL checks and mount/namespace authority are unchanged.


## Runtime policy and demand batching

[Runtime controls](runtime-tuning.md) expose residency, automatic readahead,
background writeback and dirty admission. Bounds preserve cache progress reserves;
settings are sampled at operation boundaries and are not persisted automatically.

Canonical reads resolve up to sixteen logical pages into canonical range fills.
Holes are zeroed and fragmented disk spans use bounded request submission; EOF
tails are cleared before publication. An already-resident page skips demand
warming for that window, and failed warming falls back to single-page acquisition.
Sector ownership publishes with the filled canonical pages; physical metadata
neighbors retain their writeback masks. Kernel RAM copies use the qualified
GPR-only ERMS/FSRM implementation.


## Concurrent ext2 operations

At most eight heap-owned sessions per mount carry separate staging, allocation
hints and retry histories. Same-inode writes retain whole-call append ordering;
readers use inode read leases. Discovering an unheld lower-numbered group records
it for a restart: discard unpublished staging, release leases and reacquire the
expanded set in ascending order. Held groups remain pinned through the operation's
fences. Full-group allocation hints do not retain unrelated group locks.

Inode-table and group-descriptor pages contain independently owned records.
Publication writes whole changed records only; it cannot overwrite another
operation's neighboring record with stale staged bytes. Global free-space deltas
are reserved under a short accounting mutex before publication, with reserved-space
and overflow checks, then current totals are merged into the superblock. Group
leases protect the associated bitmaps. Failed preparation publishes nothing;
post-publication failure poisons the mount and all sessions. This is not journaling
or rollback of partially persisted writes. Crash-time counter discrepancies remain
subject to ext2's unclean-filesystem recovery policy.

Independent commits hold shared domain and physical-cache publication leases;
each owns its exact dirty credits. Flush, alias changes and retirement use
exclusive admission. A publisher drops both shared leases before throttling or
writeback. Deferred overwrite generations are shared by all sessions, and a
flush cleans only its captured generation, preserving later publications.

Structural namespace/ACL/truncate operations retain exclusive lifecycle admission.
A first shared write fault enrolls the inode for mount-wide write protection.
Successful full revocation removes it. Partial revocation keeps it enrolled.
An edit visits only potentially writable sources, independent of the number of
read-only files and executables cached on the mount.
No cache-domain or inode data lease survives a user copy.

`test-ext2-concurrency` forces independent group commits to rendezvous at their
fences, checks packed records, restart ordering and shared poison, then runs e2fsck.
Live cache tests prove overlapping publication credits and exclusive-flush exclusion.
`vm.ext2_peak_publishers` reports the observed boot-long peak, not a promise that
any particular workload reaches it. Small files allocating in the same group can
still serialize. HTree validation and directory indexes are documented in [ext2](ext2.md).

Each canonical range fill resolves layouts into bounded domain scratch.
The admission lease spans mapping, I/O and publication. Borrowed output layouts
expire with that lease; the inode-local range cache may retain backend proofs
under the invalidation contract below. Fully owned physical cache pages can drop their clean
read shadow. Partial metadata neighbors retain masks until ownership retirement.

### Range retirement

`Source::retire_range(first, count)` takes page indices under exclusive file-domain
and filesystem mutation admission. It revokes affected translations and retires
cache aliases before storage may be reused, preserving resident pages outside the
range. The caller must ensure those retained pages keep their storage mappings.
When shrinking a file, ext4, ext2 and FAT32 retire whole pages beyond the
new EOF. A surviving partial page keeps its resident frame through the layout
update. Failure can retire a prefix without authorizing reuse of the remaining
backing. Final destruction of an unlinked ext2 or ext4 inode additionally
marks the source irreversibly dead, allowing
canonical dirty data to be forgotten after all observers disappear. This does not
bypass failed/pinned/frozen state or physical-neighbor alias retirement. Cache dirty
accounting is decremented only after atomic admission succeeds.
`discard()` is the whole-source convenience operation. Runtime ext2 reclaim batch
policy is documented in [runtime tuning](runtime-tuning.md).

## Range mapping and write preparation

`Source::map_range` resolves up to 64 logical pages under exclusive domain
and filesystem admission. Layouts describe partition-relative allocated slices;
empty layouts describe holes. Their lease is the caller's admission: do not retain
borrowed outputs across unlock, mutation or backend replacement. A failed call
invalidates the whole output. The one-page backend callback remains available
for filesystems that cannot expose a whole physical run.

Backends may instead provide `Source::range`: a bounded contiguous logical byte
range with a partition-relative disk offset, or an explicit hole. Generic VM code
clips these runs into page layouts and validates alignment, overlap and overflow.
It owns a sixteen-entry, inode-incarnation-local `RangeCache`, protected by exclusive
Domain admission. Backend run size is currently bounded to 64 KiB. Range entries
carry a layout generation; epoch saturation disables retention rather than wrapping.
An error or malformed backend result is never cached. No I/O, allocation or new
shared lock is needed for a cache hit. FAT32 retains the page callback.

Call `invalidate_layout()` before layout mutation/reuse, including preparations
that can fail. `retire_range` invalidates before its first fallible action; discard
and final source retirement therefore invalidate too. Ext2 and ext4 publication also
invalidates on size, sector-count or root-pointer changes. Content-only overwrites
preserve proofs. The backend must serialize these hooks with mapping queries and
cover every alias of the same inode; layout generations are not device authority
or substitutes for filesystem admission. `vm.range_mapping=0` bypasses the optional
range backend/cache and selects the original page callback for comparison.

### Preparing filesystem writes

Ext2, ext4 and FAT32 use `Source::prepare_write`. Overwrites retain existing
canonical pages. Ext2 and ext4 select `replace_in_place`. Complete 4 KiB pages
skip cold fills. Partial boundaries still acquire their old contents. FAT32 retains
bounded range warming with single-page demand fallback. Growth and hole filling
retire only affected layouts, including a former EOF tail exposed by sparse
extension. Earlier pages remain resident. Failed preparation can retire a prefix
but does not discard dirty bytes or allocate storage.

Ext4 can reserve unwritten extents. Reads return zero until the corresponding
blocks have been initialized and converted. Hole punching and zeroing have to
retire incompatible cached layouts before republishing a range.

Ext2 `posix_fallocate` uses the regular inode writer and stages only missing
filesystem blocks. Fresh blocks are zeroed before publication. The former EOF
tail is preserved through the visible bytes and zeroed where growth exposes it.
The write workspace sets a transaction size, so large requests use multiple
edits. A later error can leave earlier reservations and EOF growth committed.
Success covers the whole requested range and does not move the file offset.

An ext2 or ext4 edit can publish an updated resident layout without dropping its
canonical frame. Preparation reserves inactive physical ownership records,
validates that surviving sectors stay at their old offsets and drains old write
snapshots. A partial-page shrink can release sectors beyond the new EOF after
their physical cache shadows drain. Only relayout publication needs the
exclusive cache-domain gate. Commit copies new contents into the current frame
and changes the physical ownership records under the publication lease. On
preparation failure the original boundary bytes, aliases and mappings remain
authoritative.

FAT32 uses the same replacement operation for the resident page at a changed
EOF. It stages the new layout from the edited cluster chain and preserves the
fresh-data fence before publishing that layout alongside the FAT and directory
changes. The operation also covers extension by write. Cold EOF pages need no
replacement.

A transaction normally copies input before backend admission. A resident
ext4 overwrite can instead take a nonfaulting transfer lease. If the VM
cannot provide that lease, the caller drops filesystem locks before using
the ordinary checked copy. Only an admitted edit can publish bytes or size.

Ext2 and ext4 stage complete filesystem blocks without reading the old
contents. Partial blocks retain read/modify/write. Adjacent staged 1 or
2 KiB blocks can publish as one aligned physical cache page when ownership
and publication phase permit. Packed metadata records merge independently.
Fragmented or partial physical pages may still need neighboring sectors.

### Publishing canonical pages

Ext2 and ext4 regular writes and truncate-tail edits use `WritePage` and
`WriteBatch`. The filesystem prepares complete logical page images and
allocation layouts, including unchanged sub-blocks, holes and zero EOF tails.
The VM reserves canonical frames and sector ownership before publication.
It can reclaim cold pages to make room.

Each domain allocates resident descriptors from one-page slabs. Partial
slabs supply free slots. The last release returns the frame to the allocator.
An index entry or a live alias keeps the descriptor at a stable address.

Small retirement ranges use the inode index. Dirty-range queries skip clean
targets. Bounded writeback selects matching identity buckets without walking
the whole dirty list.

New reservations are inactive: they neither route physical accesses nor mask
physical writeback. A non-mappable `ReplacementPin` reserves uninitialized
private frames without copying replacement bytes; only publication initializes
them. No contents lock survives preparation.
Failed preparation cancels its prefix without changing old bytes. Existing pages
keep their identity and data until commit. Publication copies the complete private
images, marks them dirty and activates sector ownership under the backing gate.
Resident EOF validity publishes with bytes, so writeback does not depend on the
later VFS inode metadata copy. Equivalent layouts may merge extents differently;
ownership comparison uses sectors, not extent counts.

After publication, finish releases pins and retires fully superseded physical
shadows. Partial physical pages retain neighboring metadata. Both buffered
and synchronous ext2 and ext4 edits use the canonical path. Journaled
edits also retain the snapshots needed for replay. FAT32 routes physical
writes through the same ownership checks.

Private staging and shared copies use general registers. Short writes
preserve accepted prefixes. Failed copies and failed preparation leave
the replacement unpublished.


## Dirty scheduling and completion

Dirty entries form an intrusive per-object list. First dirtying links a page;
version-matched completion (or authorized dead-source retirement) unlinks it. Dirty indexed pages retain their object, and a budget parent must outlive its
children and outstanding selection pins. There is no allocation on these paths.
Flush snapshots the original list tail, pins bounded batches and sorts their
pages for contiguous I/O. Newly appended pages and newer versions stay dirty;
a fence never acknowledges a write it did not cover.

Two intrusive queues select devices, then their dirty objects. A background step
rotates both levels, attempts one bounded batch and releases its object/device
pins after completion. Busy/failed/frozen owners do not authorize replay or epoch
changes. One device cannot consume every turn merely by having many dirty inodes.
The worker remains single-threaded; this scheduling does not claim parallel-device
throughput. Dirty admission charges each device for physical and child pages plus
separately owned publication credits. Global progress reserves remain enforced.

`vm.dirty_age_ms` delays background eligibility (default 100 ms); pressure, the
device background threshold and explicit synchronization bypass age. It is not a
maximum completion latency: busy owners, I/O and bounded worker turns can delay
completion. Changing it does not drop pages or change durability guarantees.

The background watermark is `vm.dirty_background_percent` of cache capacity,
clamped below the effective device hard limit. Ext2 concurrent producers above
that watermark help one bounded domain batch, then take a proportional delay up
to `vm.dirty_pause_us` outside domain/publication leases. Zero disables this early
producer help/delay; hard admission and background progress still apply. Unrelated
devices do not contribute to that delay. Bounded reservation retries rotate file
and physical owners rather than drain and fence the entire filesystem.

Reclaim completes only the retiring canonical page and overlapping physical
neighbors before dropping aliases. It does not flush unrelated dirty pages in the
inode or mount. Ownership fills likewise require completed writes, not a device
persistence fence. Unknown completion retains driver backing and poisons the
owner; completion-only cleaning never licenses DMA reuse on uncertainty.

Explicit fsync always calls the physical-device fence even if every relevant page
was previously completed and reclaimed. Its obligation therefore survives cache
residency without a per-page persistence ledger. Buffered ext2 retains physical
dependency ranges per inode until its explicit fence; open descriptions separately
observe the medium's writeback-error sequence.

`cache::complete` accepts up to sixteen pinned, ordered object/page-range
dependencies. It validates the whole description before I/O, then completes each
range and fence before starting the next. Failure leaves later dependencies
untouched; uncertain failures poison backing. A caller holding the external gate
marks that dependency held. Graph stability and object lifetime are caller-owned;
this is a synchronous ordered list, not an asynchronous journal or arbitrary DAG.

Regular-file fsync revokes that source's writable mappings and completes canonical
data. Buffered ext2 then closes retained allocation/inode dependencies, falling
back to the whole mount for unknown or overflowing ownership. FAT32 and synchronous
ext2 retain inode-record/directory-entry closure; packed pages can incidentally
persist neighboring records. Directory fsync, filesystem sync and clean shutdown
drain the whole filesystem. Ordinary buffered ext2 structural edits do not imply
a drain. See [synchronization semantics](filesystem-sync.md) for error observation
and full/data-only intent.

## Buffered structural publication

`partition::Writer::defer_metadata` opts ext2 into single-gate publication of a
complete staged edit. Dirty metadata remains in the physical cache; canonical
file bytes retain their existing ownership. The mount-wide mutation generation
covers deferred edits, including those whose pages background writeback already
completed. It is cleared only through an explicit successful mutator sync.

`Domain::metadata_dependencies` enables tracked structural dependencies.
`WritableView::write` records physical ranges against the publishing `Source`;
unknown owners mark the domain for full closure. The source's 128-range coalesced
union survives background completion and reclaim. `Source::sync` drains canonical
data, that union and the inode-record range, then fences once. Overflow, unknown
edits and retiring a source with pending ranges force full closure. Only successful
sync clears proofs. Packed physical pages may include unrelated metadata.

Full/data-only intent reaches the source; both retain required size/allocation
metadata, and packed inode fields may include timestamps. `MS_SYNC` uses this
inode closure for buffered ext2. FAT32 and synchronous ext2 keep their prior
regular-file path. See [synchronization semantics](filesystem-sync.md) for error
cursor ownership and conservative directory/namespace fallbacks.

A shared write fault fills and pins its canonical page before reserving physical
publication credits. Filling a newly allocated page may flush dirty physical
backing; doing it inside publication would recursively acquire that lock.
The temporary frame pin survives pressure/synchronization without holding a
contents lease. Dirty/PTE admission follows under the normal publication gate.

## Reusable operation scratch

`memory::acquire_scratch` / `release_scratch` provide exclusive mapped storage
for VFS transfer buffers, ext2 and ext4 mutation sessions and ordinary AHCI/NVMe staging.
These are private temporary bytes, not another filesystem data cache. A warm
borrow/return performs no page-table allocation or TLB retirement. The operation
can sleep or migrate. Its token identifies the lending shard and generation.
Each mutation session reconstructs its workspace on borrow, resetting ownership and
transaction bookkeeping while leaving unused byte arrays unspecified.

Each retained allocation owns a descriptor. A borrower first looks for
matching idle backing on its local shard, then on other CPUs. If the page
budget is full it can replace idle entries. Active entries stay with their
owners, including quarantined DMA backing.

| Control | Meaning |
| --- | --- |
| `vm.scratch_pages` | Retention budget in pages, including preparing and active pooled loans. See [runtime tuning](runtime-tuning.md) for sizing. |
| `vm.scratch_hits`, `vm.scratch_misses` | Boot-long counts of reuse and requests for new backing, sampled independently. |
| `vm.scratch_backing` | Pages currently charged to the pool. |

Excess borrowers allocate directly. Setting the budget to zero disables
reuse. Neither case imposes a new limit on concurrent operations.

`trim_heap`, allocation-failure recovery and the cache pressure worker reclaim
only idle entries. A lower runtime limit takes effect as borrowers return and the
worker trims; it never revokes an active buffer. Pool locks cover metadata only,
never page allocation/free or waits. Reserved block-writeback staging stays prepaid
and independent, and VFS retains its one-page stack fallback on allocation failure.
Driver staging returns only after the existing ticket-retirement gate succeeds;
quarantined requests keep their storage. No pool destructor silently frees uncertain
backing. Tokens follow PageAllocation's explicit single-owner transfer convention.

Reused contents are not zeroed. Callers must initialize all bytes exposed to users
or devices, and must end object lifetimes before returning raw workspace storage.
Bootstrap memory tests cover no-shootdown warm reuse, stale generations, size changes,
failed growth/stack fallback, cross-CPU return and concurrent trim of held buffers.

Sleepable canonical-page retirement waits for physical-cache publication and
writeback serialization before invalidating an alias. Background physical
writeback does not need the inode Domain gate, so a nonblocking lock refusal is
not proof that all resident pages are unevictable. The generic invalidation API
keeps nonblocking behavior by default; opting into serialization waits never
bypasses dirty pages, frame pins, freeze or ownership checks, and requires the
caller to hold no contents lease or lock needed by the pending I/O.


The ownership index hashes physical pages and retains an eight-bit sector mask
plus logical offsets for each owner. An aligned 4-KiB page normally contributes
one node instead of eight. Disjoint 1/2-KiB data or metadata neighbors can share
a physical page; overlapping claims, including inactive write reservations,
remain forbidden. Only active owners participate in raw-I/O routing and physical
writeback masks. Unaligned partitions, fragmented layouts and holes use the same
representation. Domain admission, alias locking and physical-writeback ordering
are unchanged; the index does not create a second writable copy.


## Batched page transitions

Canonical fills select and pin up to 64 cache entries under one index admission.
Replacement writes use the same selection policy, with reservation chunks bounded
by `vm.page_batch_pages` (default 32). Total IRQ-masked victim scanning is bounded
to the former single-selection budget, not multiplied by the batch length. Frame
allocation, contents waits and retired-object destruction occur after unlocking.
Failed replacement admission releases every output pin and leaves existing bytes
unchanged; clean uninitialized entries remain available for cancellation/reuse.

`WriteBatch` retains domain/inode publication exclusion. New physical ownership
claims are admitted together under the backing writeback and alias locks; overlap
rolls back the entire claim prefix. Publication locks contents in logical-page
order, checks every error before copying, and advances dirty versions under one
index lock. Complete page copies occur outside that lock. Bulk pin release follows
publication or cancellation. This is an in-memory publication contract, not a disk
transaction or new durability guarantee.

Retirement groups contiguous pages from one source, merges only adjacent or
overlapping physical alias ranges, and removes canonical entries before detaching
ownership. Pins prevent canonical batch removal; physical writeback/invalidation
may already have completed. Reclaim falls back to its original single candidate
when a neighboring pin blocks a batch.

Demand reclaim ages a bounded lookahead
even when a hot neighbor ends the eligible prefix; only already-cold neighbors
join that batch. Speculative admission groups clean, unmapped candidates without
forcing writeback or revoking mappings. Large range retirement may complete earlier
batches before returning an error. Prepaid per-domain scratch holds physical runs,
avoiding allocations and large stack frames in reclaim/fault paths.

File revocation skips address-space work when no mappings exist. Otherwise it
collects up to 64 PTE changes per address space, shoots down translations, then
releases removed frame pins. Private COW tail handling retains its separate
synchronization. Frames never become reusable while stale translations remain.

`vm.page_batch_pages=1` compares reservation/retirement granularity; it does not
disable all batching. Read admission, ownership, publication and revocation keep
their own bounded groups. Scalar lease APIs and single-page fallback remain;
physical-shadow cleanup and some frame/pin bookkeeping still operate per page.
Persistent I/O windows have independent admission controls; changing transition
granularity does not disable overlap.

## Persistent I/O windows

Canonical file reads and buffered writeback can retain device tickets across
application calls. The common block `RangeWindow` is also used by synchronous
range I/O: it refills completed slots, supports out-of-order completion, and drains
every accepted request after an error. Speculation uses ordinary device credits;
foreground write drains may use the existing reserved progress credit. No request
with an unknown result is replayed.

A source may retain four read windows of up to 64 pages and two write snapshots of
up to 128 pages. Pending pages are charged to the filesystem residency budget,
with combined pending ownership capped at half that budget. Runtime controls are
listed in [runtime tuning](runtime-tuning.md). A bounded registry of 16 active
sources retains their identities; the existing cache worker collects completions
every 10 ms when backend/domain admission is available. Registry or memory pressure
falls back to ordinary demand and writeback. No filesystem/cache lock remains held
between window calls.

Read destinations stay private and uninitialized until collection. A generation
change, cancellation or intervening writer prevents publication. Cancellation
abandons only unsubmitted work; accepted reads drain through driver-owned staging.
Reclaim can cancel pending reads. Sequential refill reserves a full window rather
than shrinking commands to the amount consumed by one application read.

Write snapshots retain page versions and layout pins. Pending pages remain dirty
and charged; completion cleans only unchanged versions. A page cannot enter a
second write snapshot until its earlier request retires. This preserves disk write
ordering while allowing the application to redirty its cached contents. Snapshot
storage uses the shared scratch pool; device submissions own their DMA staging.

Explicit sync drains outstanding writes before taking its dirty snapshot and
issuing the normal persistence fence. Pressure completion counts pages cleaned
by previously submitted windows as progress, even if no new batch is needed.
Layout retirement, truncate, destruction and
reclaim drain writes before releasing their storage. Read-only cancellation does
not imply that writes can be cancelled.

Buffered canonical writes initiate this overlap. Mapped-only dirtying and other
filesystem adapters continue to use their existing background/sync callbacks.
The domain gate still serializes preparation and collection; this is bounded
asynchronous I/O ownership, not lock-free filesystem access. Profiling separates
read preparation, write preparation and write completion from page-fill counters.

Read preparation initializes sparse holes only. Allocated extents overwrite their
private destinations through successful I/O; publication still requires the whole
window to succeed. EOF tails are cleared after reading allocated tail storage.
`vm.read_zero_full=1` retains full-page prezeroing as a diagnostic comparison.
The common layout helper is tested across every fragmented-sector mask, including
fully sparse and fully allocated pages, with boundary canaries.

### Bounded completion transitions

`vm.io_completion_pages` bounds groups of writeback version checks and read/write
pin release (default 32, range 1–64). Write completion takes page-content locks
in logical-page order, then the index and only the affected shards. It cleans
only the captured version, clears pending ownership, releases content locks and
finally releases pins. Reclamation cannot recycle a still-locked descriptor.
Read cancellation retains its existing publication checks; backing references
are released outside the index. No backend callback runs under these locks.

Setting the control to one compares scalar retirement with batching; affected-shard
locking remains enabled in both modes. Immutable snapshots still isolate accepted
writes from later application changes; batching does not remove that copy or
change synchronization semantics.

## Compilation and memory-pressure qualification

`make -j32 test-cache-scale` installs a 1 GiB file on an 8 GiB guest.
The default is ext4. Set `ROOT_FS=ext2` to test the legacy format.
Each page carries its disk offset. The guest checks every byte on a cold read
and reread, faults anonymous memory until at least a quarter of the cached
frames have yielded, then releases the anonymous mapping and reads the file
again.

The test disables compression during anonymous allocation to create
physical pressure. It shuts the guest down and checks the volume with host
e2fsck. `test-compression-pressure` separately exercises anonymous pageout and
restore in 256 MiB. Set `CACHE_SCALE_MIB=4096` on `test-cache-scale` to repeat
the same checks with half the guest RAM in file data.

### Native compile benchmark

`make -j32 benchmark-compile` boots a fresh disk root with the packaged GCC
and CMake sources, configures Release with Unix Makefiles, then forces the
same 24 translation units to rebuild twice at 1, 4, 12 and 24 jobs. It samples
cache counters at each boundary. The first and repeat samples describe passes in the
same boot.

Configuration and earlier passes can already have brought headers
into RAM. For a Linux-hosted compiler comparison, run
`sh tests/toolchain/compile-matrix.sh /path/to/configured/build` in the Tunix
cross-build environment, with compiler caching disabled.
`make -j32 test-cmake` separately runs the complete native build, stages the
installation and checks a mixed C/C++ project with the rebuilt CMake and CTest.

On the Ryzen 9950X, the 24-object runs below used the same CMake 4.5.0
translation units. Tunix ran in KVM with 24 vCPUs, 18 GiB and an AHCI ext2
root. The Linux column used the Tunix cross compiler directly on the host.
Compiler caching was disabled. Times are seconds, first pass / repeat.

| Make jobs | Original Tunix | RAM-scaled cache | Current Tunix | Linux-hosted cross build |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 110.79 / 113.43 | 87.58 / 87.95 | 28.53 / 28.58 | 17.19 / 17.17 |
| 4 | 47.60 / 48.22 | 25.96 / 26.57 | 8.34 / 8.26 | 4.93 / 4.92 |
| 12 | 44.79 / 44.23 | 13.48 / 13.75 | 5.00 / 4.89 | 3.08 / 3.13 |
| 24 | 39.56 / 41.23 | 10.73 / 10.83 | 4.58 / 4.46 | 3.15 / 2.97 |

The full native Release build configured in 5.70 s and compiled and linked in
81.70 s at 24 jobs. Before the loader, heap and directory lookup changes these
phases took 299.54 s and 234.52 s. The guest installed the rebuilt CMake and
ran the mixed C/C++ project with its CTest. Offline e2fsck passed after shutdown.
The recorded Linux-hosted cross build took 45.95 s to compile and link. Its
SDK configuration took 1.71 s. The native configuration runs target probes.

In separate runs of the same 24 object recipes, the 24 serial CMake progress
commands fell from 47.19 s to 0.39 s after startup symbol lookup began using
the ELF hash tables. With that loader, using permanent frame mappings for
single-page heap allocations reduced the serial object build from 36.70 s
to 31.81 s. The directory lookup changes brought it to 28.15 s. The repeated
parallel build accumulated 9.65 s of exclusive file-domain waits across the
workers before the directory changes and 0.0033 s afterward.

A separate serial compile of the same 24 preprocessed inputs reduced guest
TLB shootdown requests from 512,768 to 303,303 and remote CPU targets from
4,940,585 to 119,096. These counters include the measurement commands.
The pass took 25.99 s, of which 22.14 s was charged to userspace. The
Linux-hosted cross compiler took 16.43 s on the same inputs. A future
comparison can profile `cc1plus` on those inputs to isolate the remaining
gap from header lookup and CMake process startup.

Both file sizes produced zero additional backend fills on the first reread
in the 8 GiB guest. The table counts 4 KiB frames across the whole guest
cache. The last pass checks every byte again after releasing anonymous memory.

| File | Cached after reread | Anonymous memory touched | Cached under pressure | Cached after final read |
| ---: | ---: | ---: | ---: | ---: |
| 1 GiB | 263,218 | 6,192 MiB | 197,146 | 262,793 |
| 4 GiB | 1,052,042 | 3,424 MiB | 788,447 | 1,051,699 |

### Locking boundaries

| Operation | Synchronization cost |
| --- | --- |
| Cached pathname component | One name shard for the dentry pin, plus namespace and search-permission checks |
| Cached executable, ext2 or ext4 data page | One page-index shard for the pin, followed by its contents lock |
| Independent cold ext2 or ext4 data | Inode/lifecycle read lease spanning I/O, short mount admission for layout and publication |
| Shared writable page fault | Inode mutation and domain exclusion through mapping publication |
| New directory entry or rename | Namespace mutation admission and backend structural transaction; independent directories still serialize |
| Explicit whole-mount sync | Visits sources for outstanding windows, dirty bytes and dependencies, then fences the device |
| Whole-media ownership change or broad identity invalidation | Validates the affected object's resident list before removing entries under index exclusion |

Most alias removals use bounded page batches. The all-or-none preflight for
a whole-media epoch change can still hold the index with interrupts masked
for time proportional to that object's residency. This matters when qualifying
unmount or block-device handoff latency after a large workload. A cache hit
or an independent file open does not perform that scan.

The Linux VFS locking table spells out per-directory exclusion for creation and
cross-directory ordering for rename. That is a useful comparison for workloads
dominated by parallel tree edits. FreeBSD describes file data as VM-object
pages shared by mappings and filesystem I/O. Tunix preserves one canonical
inode/page owner through buffered reads, exec, mmap and reclaim.
[Linux filesystem locking](https://docs.kernel.org/filesystems/locking.html) ·
[FreeBSD VM and unified buffer cache](https://docs.freebsd.org/en/books/arch-handbook/vm/)

## Remaining scope

The implemented storage stages are complete. Separate extensions include AHCI
NCQ/larger commands, a userspace asynchronous-I/O ABI, mapped-only asynchronous
window admission, delayed allocation, journaling, disk-backed swap and larger-than-page cache
units. File-backed shared futex keys remain unsupported. The background cache
worker is single-threaded; domain preparation/collection and metadata publication
still limit scaling. Keep the measured defaults for now; the
[comparison report](storage-measurements.md#independent-stream-scaling) records the
cross-LLC limits and the evidence needed before changing queue or locking policy.


### Appending through a resident EOF page

Ext2 appends preserve the physical sectors already allocated to the old EOF
page. The VM can keep that page dirty while a canonical replacement extends
its valid prefix. Preparation cancels speculative reads and invalidates layout
proofs. It checks the resident extent list for coverage of every newly written
byte within that page.

An allocation into a hole or a new sub-page block still
retires the affected ownership before publication. Sparse extensions also take
the normal retirement path. Filesystems opt in only if partial-block reads
observe the canonical cache and replacement clears bytes past the new EOF.
The writeback version check protects changes made after a snapshot was issued.
Explicit synchronization uses the existing file and device boundaries.
