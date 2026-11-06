# VM, page cache and storage performance plan

Approved scope: build a shared kernel VM/page-cache and writeback foundation,
then adapt ext2 and FAT32. V0--V8 are complete; remaining limits and measured results are recorded below.
This is an implementation note, intentionally outside the Doxygen sidebar.

## Architecture and contracts

Ordinary reads/writes and future file-backed faults share one authoritative
resident copy keyed by stable backing identity and file-page offset. Rename,
hard links and namespace detach must not change that identity. Cache residency
grants no descriptor, mapping, mount or service authority.

Evolve the existing cache, dirty-version tracking, media epochs and asynchronous
block interfaces. Do not create a second independently writable copy of file
bytes above the physical-media cache. Regular-file pages ultimately belong to
file objects; metadata retains device/block identities. Transition requires
explicit quiescence/invalidation and coordination with allocation and block reuse.

Use 4-KiB physical pages initially, bounded configurable budgets, metadata/request
reserves, sharded indexing and a replacement policy resistant to sequential scans.
Anonymous/shared-memory objects may share lifetime/accounting abstractions but
are not disk-cache pages. No anonymous eviction without swap. Device streams,
MMIO and protected service mappings retain their special contracts. Immutable
embedded files may retain their permanent backing.

Backend callbacks and teardown run outside VM topology, cache index and namespace
locks. Fault integration uses prepare/unlock/I-O/revalidate/install. File-backed
MAP_SHARED dirties the file object; MAP_PRIVATE writes COW into anonymous pages.
Truncate and reclaim require reverse-mapping coordination and TLB retirement.
Preserve executable snapshot stability and authenticated service identity until
separately qualified demand-paged execution replaces snapshots.

Writeback has bounded dirty budgets, throttling, per-backing fairness and reserved
resources. Completion must not clear a newer dirty version. Device completion
and durable completion are distinct. Metadata eligibility follows filesystem
persistence dependencies; batching is not a journal or power-loss atomicity.
Uncertain writes retain backing and sticky errors, with no automatic replay.

Pure buffered overwrites may return before media durability; fsync,
fdatasync, synchronous-open modes and shutdown provide explicit durability.
Retain synchronous mode for diagnostics. Initially keep immediate allocation;
delayed allocation, journaling, swap and general device recovery are separate.

## Stages and acceptance

| Stage | Deliverable and acceptance |
| --- | --- |
| V0 | Reproducible storage-only benchmarks and VM/cache/I-O counters. Separate cache hits, backend reads, allocation scans, requests, flushes and waits; measure through final fsync, cold/warm reads, concurrent files and files larger than cache. Preserve commands, configuration and raw results. |
| V1 | Shared backing identity, page-state, lifetime, invalidation and coherence contracts. Test aliases, stale epochs, concurrent fill, failed preparation and teardown. Define the migration boundary so physical/file cache aliases cannot become incoherent. |
| V2 | Dynamically backed cache pages, bounded configurable capacity, clean-page reclaim and generic buffered reads with a production filesystem client. Validate pressure, fault injection, short/EOF/hole reads, concurrent fill, mutation exclusion and exact persisted bytes. No file-backed user mmap yet. |
| V3 | Bounded multi-page requests, adjacent-I-O merging, asynchronous completion and adaptive readahead. Respect DMA lifetimes, transfer limits, flush ordering and reserved progress capacity. |
| V4 | Bounded dirty writeback, throttling, synchronization/error reporting and filesystem dependency gates. Preserve newer dirty versions and retain uncertain backing. |
| V5 | ext2/FAT32 integration, sequential allocation hints, bitmap scans, contiguous runs and bounded metadata batching. Preserve ACLs, metadata protection and executable leases. |
| V6 | Coherent inode-data ownership migration, file-backed mmap, reverse mappings, truncate/shootdown and mapped-page reclaim. Qualify shared coherence and private COW. |
| V7 | Finer per-inode/allocation-group concurrency, demand-paged executable integration and measured tuning. |

Run host production-code tests plus sequential KVM functional profiles. VM/wait
changes require required MWAITX on the 9950X (WAITPKG on N100), AUTO and masked
fallback coverage. Pin performance vCPUs/helpers, run no concurrent builds/stress,
and distinguish functional tests from hardware performance evidence. Compare
AHCI and NVMe, identical host caching, data larger than the cache, final fsync,
disk-full and injected failures. Verify byte contents, clean reboot and e2fsck;
interrupted-write tests retain ext2's explicit non-journaled recovery limits.

## Starting state

Before V0, the cache had 128 embedded 4-KiB entries and eight metadata-reserved
slots, a global index lock, per-entry contents locks, versioned dirty tracking,
exclusive writable-media epochs and a background writeback worker. Writable
ext2/FAT32 share a physical device cache. Executable pages fault from immutable
full-file snapshots. V0--V5 preserve those identities during migration; file-backed user VM remains
a separate stage. Structural edits still commit synchronously.

References: [Tunix cache foundations](vfs-foundations.md),
[writable filesystems](writable-filesystems.md), [block I/O](storage.md),
[executable snapshots](disk-exec.md),
[FreeBSD VM architecture](https://docs.freebsd.org/en/books/arch-handbook/vm/),
[Linux iomap](https://www.kernel.org/doc/html/latest/filesystems/iomap/operations.html).

## V0--V2 review checkpoint

Implemented: fsbench fresh/overwrite/concurrent-file workloads and exact offline
readback; kernel cache and ext2 mutation counters; shared backing/page/coherence
contracts; dynamic payload frames, configurable bounded admission, prepaid
metadata descriptors, second-chance replacement, clean frame reclaim and generic
buffered reads used by both partition view types. Writes remain synchronous.
Kernel ownership tests include concurrent fill, OOM, budget refusal, frame return,
cross-page reads and writeback larger than the original pool.

The physical cache remains canonical through this checkpoint. The approved V5 scope keeps physical identity; V6 owns coordinated
inode-data migration and file-backed mmap. Descriptor index sharding,
large folios, general cold-cache controls and latency distributions remain later
measured extensions. The bounded short global index lock is retained for now;
batching its flush scans removed the first expanded-cache performance regression.

Evidence and qualification limits are recorded in docs/storage-benchmark.md and
docs/vm-cache.md. The plan commit is f0c587d; the V0--V2 implementation checkpoint is bbca3fa.

## V3--V4 implementation checkpoint

Implemented together: optional bounded range callbacks; adjacent missing-read
and dirty-write merging; device-ledger asynchronous completion with prepaid
64-KiB progress staging; event-driven, extent-clipped adaptive readahead with
nonoverlapping horizons and explicit retirement; bounded background batches;
per-backing/global dirty reservations and producer throttling; filesystem
publication gates; version-safe fences and sticky error retention. Ext2/FAT32
use the gates while retaining synchronous per-edit commits.

Contracts and limits are in docs/vm-cache.md; measurements and validation evidence
are in docs/storage-benchmark.md. V5 implements filesystem batching and allocation improvements; V6 owns coherent
inode-data migration. V6 and V7 are implemented below.


## V5 implementation checkpoint

Implemented: larger bounded write staging, ext2 group allocation hints/bit scans,
contiguous backend reads, FAT chain cursors, full-page replacement without a
read-before-write, deferred pure overwrites, open-time synchronous flags and
FS_SYNC diagnostics. Newly allocated data is fenced before reachability metadata;
structural edits drain pending overwrites, and ext2 privilege-bit removal is
fenced before replacement data. Disk-full rollback and delayed-error tests are
part of the host mutation suites. Qualification and pinned AHCI/NVMe comparisons
are recorded in [storage benchmarks](storage-benchmark.md).

Approved scope adjustment: retain the canonical physical cache through V5.
Inode-keyed resident-data migration moves to V6, together with file-backed mmap,
sub-page ownership for 1/2-KiB ext2 blocks and FAT clusters, and coordinated
physical-alias retirement. Do not introduce an independently writable inode cache.


## V6 completion

V6 implements canonical inode/page residency for ext2/FAT32, checked 512-byte
extent ownership, descriptor-authorized nonexecutable MAP_SHARED/MAP_PRIVATE,
private COW, reverse mappings, shared-write admission/write protection, msync,
truncate/EOF SIGBUS, fork/split/protect/unmap and mapped-page reclaim. Ordinary
contracts and limits are in [vm-cache.md](vm-cache.md) and
[userspace.md](userspace.md), rather than a second implementation checklist here.

The approved geometry rule is enforced: filesystem blocks must be at least the
device logical sector size. Live ext2 tests cover 1/2/4-KiB blocks on 512-byte
logical sectors; native-4-KiB rejection of smaller blocks is host-tested. FAT
continues requiring matching filesystem/device sector sizes.

Qualification includes the full host suite and Doxygen; required MWAITX with
actual helper attempts, AUTO and masked-PAUSE service/self-test profiles; AHCI
and NVMe ext2/FAT32 mapping/persistence fixtures with independent filesystem
checks; indexed ext2; and UEFI persistent-root reboot/shutdown/power-button tests.
Live tests exercise aliases and buffered I/O, private/fork COW, checked-copy
faults into mappings, EOF/truncate/regrowth, permission ceilings, unlinked/closed
file lifetime, 1,100-page residency pressure and concurrent stores/fsync/truncate/
fork. Kernel tests cover failed-fill reference retirement, frame-pin lifetime,
atomic invalidation refusal, allocation/fence failures and prepared-source
replacement. Logs use `build/v6-*`; pinned storage evidence is in
`build/storage-v6-qualified-{ahci,nvme}/`.

## V7 completion

Implemented typed runtime controls and native `sysctl`, scoped network worker
budget tuning, benchmark setting/readback capture, logical demand warming and
leased ext2 demand-paged executable sources. See [runtime-tuning.md](runtime-tuning.md)
for authority, bounds, generations and failed-copyout semantics.

Regular ext2 writes use per-operation staging, inode admission and ordered,
restartable allocation-group leases. Packed metadata publication preserves adjacent
records; short accounting reservations merge current global free counts. Shared
cache publication credits allow independent groups to commit concurrently, while
flush and retirement retain exclusive admission. Shared dirty generations prevent
an older flush from cleaning a newer deferred overwrite. Post-publication errors
poison all sessions; no partial-publication rollback or journal is implied.
Structural namespace/ACL/truncate operations and mapped-write admission retain
exclusive lifecycle exclusion. FAT32 retains its serialized mutation path.

Qualification includes host overlap/error/accounting tests with independent e2fsck,
indexed 1/2/4-KiB ext2 mapping/mutation tests, AHCI/NVMe, FAT32, privileged disk
execution, persistent-root power transitions, scoped network management and
required MWAITX/AUTO/masked service profiles. Pinned runtime-controlled storage
measurements and their limitations are in [storage-benchmark.md](storage-benchmark.md).
The live peak-publication counter reports actual overlap; same-group workloads
may still serialize. Host forced overlap proves independent group progress, not
production workload scaling.

Runtime controls do not provide a Linux numeric sysctl ABI, mutable global procfs,
implicit persistence or permission to enable unsupported CPU instructions.
File-backed shared futex keys remain unsupported. These results do not establish
Linux/FreeBSD performance parity or new physical-hardware qualification.

## V8: HTree validation reuse

Implemented committed-directory proof retention across unrelated mutations,
private transaction proof storage, large-directory read-count/timing coverage and
parallel immutable-reader tests. Existing lifecycle exclusion provides the
per-directory version boundary; no extra generation counter is needed until
structural writers and readers may overlap. See [ext2.md](ext2.md) for contracts
and the test matrix.

Evaluated imported multi-block linear-directory conversion: retained the existing
linear path because arbitrary directories exceed bounded edit scratch. A future
bounded rebuild/publication design is required before enabling that conversion.
VFS directory walks still serialize through the cache-domain gate; host parallel
reader tests do not establish parallel syscall throughput.
