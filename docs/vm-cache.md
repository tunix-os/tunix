# Shared cache and VM backing contracts

This document records the V1 foundation. File-backed user mappings and deferred
filesystem writes remain later stages of the private `docs/vm-cache-plan.md` implementation note.

## Identity and authority

A cache Object is a counted backing incarnation, not an inode number or pathname.
Its address cannot be reused while indexed entries, callers or asynchronous work
hold references. The context owns all mount/device lifetime needed by callbacks.
Two aliases of one backing must obtain the same Object. Namespace views, open
files and capabilities determine access independently; a cache hit grants none.

The current disk adapter publishes exactly one Object per registered device.
Partition slices translate offsets into that common identity. Writable ext2 and
FAT32 continue using this canonical physical cache through V2. Creating a second
inode-indexed writable cache above it is forbidden. V5 migration must quiesce old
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
mappings, inode-based data migration and deferred dirty writes are not implemented
by this stage.
