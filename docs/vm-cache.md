# Shared cache and VM backing contracts

This document records canonical file-page ownership, regular-file mappings,
range I/O and writeback. The implementation plan is in `docs/vm-cache-plan.md`.

## Identity and authority

A cache Object is a counted backing incarnation, not an inode number or pathname.
Its address cannot be reused while indexed entries, callers or asynchronous work
hold references. The context owns all mount/device lifetime needed by callbacks.
Two aliases of one backing must obtain the same Object. Namespace views, open
files and capabilities determine access independently; a cache hit grants none.

The disk adapter publishes one physical Object per registered device. Metadata
and nonresident file data use that object. Each ext2/FAT32 regular inode also owns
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
Filesystem blocks must be at least the device logical sector size: ext2 1/2-KiB
blocks remain valid on 512e, but not on 4Kn. Read-only sources retain frozen media
leases, so their clean physical copies cannot diverge through another writer.

## Page state and ordering

An indexed entry pins its Object. Admission pins the entry before releasing the
index lock; its contents mutex serializes fill and access. An uninitialized entry
is not readable. A successful fill publishes initialized bytes; failed fills
release the caller's pin and can be retried. Concurrent misses converge on one
indexed entry. A lease never escapes to userspace or authorizes device DMA.

A writable lease marks dirty and advances its version before exposing bytes.
Writeback pins the page and snapshots that version. The page remains dirty until
the durability fence succeeds; a later version survives an older completion.
Non-EAGAIN write/fence failures poison the backing and retain its pages. Failed
reads do not poison the medium. No timeout or peer death proves DMA retirement.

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

## File mappings and lock order

Regular ext2/FAT32 descriptors support MAP_SHARED and MAP_PRIVATE. Both require
readable descriptions and READ/MAP_READ rights. Shared writable admission also
requires a writable description, WRITE/MAP_WRITE rights and a writable original
attachment. Private COW writes require no disk-write authority. The permission ceiling survives mprotect, fork and descriptor close. Regular
file mappings are nonexecutable in this stage: mutable shared aliases cannot
back executable translations. Executables retain the existing immutable image
path until demand-paged executable ownership is qualified separately. W^X
remains enforced. Mapping ownership pins the open description, inode and
mount until a sleepable reaper drops the final backing reference.

File faults capture backing/offset/generation under VM locks, prepare cache data
outside those locks, then revalidate before installation. Shared write faults
reserve mutation authority, allocate holes and clear privilege bits before dirty
admission and writable-PTE publication. Writeback first write-protects shared
aliases and waits for shootdowns. The next store must fault and mark dirty again;
no dirty-bit sampling race can silently lose an already writable alias.

Lock order is mutation reservation (writers), filesystem domain, filesystem I/O
lease or VM topology, then page locks. Backend fill and checked user copies never
run with VM topology or filesystem I/O locks held. Reverse-map publication uses
a short membership lock; retirement snapshots space pins before taking topology.
Fork retries outside topology when retirement closes new-space publication.
Splits in an already pinned space reserve membership capacity before commit.

Truncate withdraws cached aliases before block reuse; complete pages beyond EOF
are removed even from private COW mappings and later accesses deliver SIGBUS.
Private prefixes survive; partial-page tails are zeroed without modifying a fork
sibling's private frame. OOM during private tail copying can return ENOMEM after
the backend size change, just as backend truncation can report partial progress.
Regrowth refaults from the current inode rather than resurrecting freed data.
Reclaim leaves private anonymous COW frames alone. Immutable exec snapshots and
image leases retain their existing separate semantics; this is not demand-paged
exec from mutable filesystem backing.

`msync(MS_SYNC)` flushes the owning filesystem domain and reports errors.
MS_ASYNC currently completes synchronously; MS_INVALIDATE is accepted with either
mode because aliases already share canonical bytes. munmap is not an fsync.
The initial reverse-map bound is 256 regions per inode (including fork/splits),
and file residency is bounded to 1,024 pages per filesystem within the shared
cache budget. Eviction selects the oldest eligible resident. Per-filesystem gate
serialization, per-page extent I/O and coarse sync scope are deliberate initial
limits; finer concurrency and inode-aware readahead remain tuning work.
Shared file-backed futex keys are rejected; process-private futexes remain usable.
Inode-keyed shared wait subscriptions and truncate cancellation are separate work.

## V2 implementation boundary

Cache payloads now use lazily allocated physical frames, with a 128-entry boot
budget and runtime growth to at most 2048 entries. Eight descriptors retain
prepaid metadata storage. Configuring a larger budget allocates no payload pages;
shrinking refuses retained entries/frames. Clean reclaim detaches frames under
the index lock and releases them afterward; poisoned and dirty backing remains
retained. Under low free-memory pressure the existing worker performs bounded
clean reclaim. The physical allocator never recursively calls filesystem code.

The descriptor index still uses one short lock; per-page content locks serialize
fills independently. The clock replacement grants a second chance to referenced
pages. Further index sharding and scan-resistant streaming admission need
contention evidence and remain tuning work. The fixed descriptor ceiling bounds
all scans, while batched flush selection avoids a lock acquisition per clean
entry. Writeback scratch stays bounded to 128 references and versions per batch.

Partition views use generic physical reads for unowned slices; regular buffered
file reads use the same canonical pages as user mappings.
Kernel tests cover same-page concurrent fill, exact cross-page reads, dynamic
frame return, budget refusal, allocation OOM, multi-batch fences and the existing
stale-epoch/dirty-version/failure-retention cases. Live filesystem tests cover mapped coherence, COW, fork, EOF, truncate, retained
open descriptions, bounded reclaim and concurrent writeback. Buffered overwrite
writeback is described below.

## Range I/O and speculative reads

An Object may advertise up to 16 adjacent pages per request, further limited by
its device geometry. Missing pages in a buffered multi-page read are filled in
contiguous runs; already initialized pages split those runs. Writeback sorts its
pinned snapshot by backing page and merges adjacent pages within the same bound.
There is no merging across devices, media epochs or durability fences.

Internal range operations lock contents in increasing backing-page order; public
leases still must not nest. Each callback completes before its supplied buffers
are released. The block adapter submits to the asynchronous device ledger, then
waits for completion/retirement. Its prepaid read/write gather areas are each at
most 64 KiB. AHCI and NVMe now prepay two 64-KiB writeback staging slots per device
or namespace. Ordinary queue saturation and ordinary staging allocation failure
cannot consume those slots. Range reads use ordinary credits and fall back to
single-page reserved demand reads on admission pressure. A cache flush currently
has one range request in flight, not a full NVMe queue-depth pipeline.

Sequential physical-page reads grow a speculative window from 1 to 16 pages;
nonsequential full-page accesses reset it. Small metadata probes leave the stream
intact. Accepted windows extend a tracked horizon once consumption reaches its
latter half, avoiding overlapping speculative jobs. The selected partition's
end clips every window.
This is a media-level predictor, not inode-aware logical readahead. One event-woken reader
worker consumes a 16-job queue, with at most one queued window per Object. Reads
pin their Object; page admission revalidates the exclusive epoch. The reader
holds media-transition serialization through completion. Speculation never marks
pages dirty, and failed speculative fills remain retryable by demand reads.
Retiring a view cancels queued jobs and waits for active speculation before
releasing its frozen/exclusive media lease. Read-ahead is best-effort; it cannot
consume the reserved writeback credits or turn allocation pressure into a
mandatory multi-page read failure.

## Dirty admission and publication

`begin_publication` reserves a conservative page bound before a prepared edit
publishes bytes. It may synchronously drain its own dirty backlog and make one
bounded attempt at another backing's progress. Admission limits one backing to
half the cache budget and global dirty pages plus outstanding reservations to
three quarters. Oversized edits return E2BIG; persistent pressure returns EAGAIN.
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
flushes at most 128 pages plus a fence per step; explicit synchronization visits
all dirty batches. Selection rotates through backing candidates. This is bounded
background progress, not an unbounded per-device drain or a journal.

Ext2 and FAT32 bracket staged publication through the optional paired
`partition::Writer` callbacks. Pure overwrites can defer their fence; structural
edits first retire pending overwrite data, then fence new allocation bytes before
publishing their reachability metadata. Bounded write batches amortize these
barriers. Filesystem-specific ordering and the diagnostic `FS_SYNC=1` policy are
in [writable filesystems](writable-filesystems.md). Their existing mutators cannot
roll back all prepared in-memory state after publication begins, so an admission
or I/O failure at that point fails the mount closed. The ext2 clean-state marker
remains a separate final synchronous write.

Each writeback snapshot retains pins and dirty versions through the device fence.
Only matching versions become clean; concurrent newer writes survive. Sticky
backing errors propagate through explicit sync/close and retain uncertain pages
and media ownership. EAGAIN alone means no request publication and may be retried.
No change grants crash atomicity to these non-journaled filesystems.

The diagnostic counters distinguish page-fill/write attempts from backend range
request attempts, queued/completed readahead windows, fenced writeback batches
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
copy staging, not an independently writable inode cache. Filesystem write staging
is prepaid per mount and serialized by its existing I/O guard. User-copy failure
before a batch publishes leaves that batch untouched; prior batches may survive.
Executable snapshot leases, ACL checks and mount/namespace authority are unchanged.
