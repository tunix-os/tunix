# Shared cache and VM backing contracts

This document records the shared cache, range-I/O and writeback contracts.
File-backed user mappings and inode-keyed resident data remain
later work of the private `docs/vm-cache-plan.md` implementation note.

## Identity and authority

A cache Object is a counted backing incarnation, not an inode number or pathname.
Its address cannot be reused while indexed entries, callers or asynchronous work
hold references. The context owns all mount/device lifetime needed by callbacks.
Two aliases of one backing must obtain the same Object. Namespace views, open
files and capabilities determine access independently; a cache hit grants none.

The current disk adapter publishes exactly one Object per registered device.
Partition slices translate offsets into that common identity. Writable ext2 and
FAT32 continue using this canonical physical cache. Creating a second
inode-indexed writable cache above it is forbidden. V6 migration must quiesce old
aliases, transfer ownership and invalidate overlapping physical data pages before
publishing file objects. Metadata keeps physical identities. Read-only file
objects also need an explicit stable source epoch; read-only mount flags alone
do not prevent writes through other aliases.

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

Only clean, unpinned, nonfailed entries may be replaced or reclaimed. Anonymous
memory, shared-memory objects, service mappings and MMIO are not candidates for
this file-cache reclaim. Future mapped file pages require reverse mappings and
completed TLB invalidation before physical-frame reuse.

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

## Later VM integration

File-backed fault preparation pins the backing and captures its range generation,
then releases topology locks before I/O. Installation revalidates generation,
permissions and file size. Truncate blocks new conflicting work, invalidates file
pages and mappings, completes shootdowns, and only then permits block reuse.
MAP_PRIVATE uses anonymous COW; MAP_SHARED participates in dirty tracking,
including writes through existing PTEs. Executable snapshot/image leases stay in
force until demand-paged execution is separately qualified. Unifying accounting
must not make anonymous/shared pages eligible for file-cache eviction.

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

Read-only and writable partition views now use the generic buffered-read helper,
so ext2/FAT32 exercise it in production without a second writable file-data copy.
Kernel tests cover same-page concurrent fill, exact cross-page reads, dynamic
frame return, budget refusal, allocation OOM, multi-batch fences and the existing
stale-epoch/dirty-version/failure-retention cases. File-backed user mmap, reverse
mappings and inode-based data migration remain V6 work. Buffered overwrite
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
