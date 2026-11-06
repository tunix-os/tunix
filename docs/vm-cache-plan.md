# VM, page cache and storage performance plan

Approved scope: build a shared kernel VM/page-cache and writeback foundation,
then adapt ext2 and FAT32. V0--V14 are complete; remaining limits and measured results are recorded below.
This is an implementation note, intentionally outside the Doxygen sidebar.

## Direction after V14

The [project priorities](design.md#project-priorities) favor Linux-style desktop
performance and practical low-overhead security. V15 is approved to separate
in-memory publication from persistence, buffer ordinary data/metadata updates,
merge canonical writeback and synchronize explicitly. Stronger per-edit fences
below record V0--V14 behavior, not requirements to carry into V15. Preserve live
coherence, permissions, DMA lifetime and truthful synchronization/error reporting;
accept ordinary unjournaled crash limitations. V15.1 semantics and source/test
audit are complete in [the synchronization contract](filesystem-sync.md). V15.2
implements buffered ext2 publication with whole-mount synchronization. V15.3 adds
no-read full-block replacement and committed canonical promotion. V15.4/V15.5
implement merged completion-only writes and bounded dirty pressure. V15.6 adds
selective synchronization and error observation. V15.7 completes the scoped
VM/peer/crash qualification and storage-layer attribution; performance follow-ups
are prioritized in [the report](storage-benchmark.md#v157-nvme-layer-attribution).

## V15 stages

| Stage | Deliverable | Status |
| --- | --- | --- |
| V15.1 | Ordinary buffered-I/O, explicit sync and crash semantics; source/test migration audit | Complete (contract only) |
| V15.2 | Buffered ext2 publication; whole-mount data/metadata dependency closure before deferring allocation/reachability | Complete |
| V15.3 | Canonical buffered writes, full-block no-read preparation, fewer copies, partial-write/mmap coherence | Complete |
| V15.4 | Merged asynchronous canonical writeback, redirty handling and completion independent of persistence fences | Complete |
| V15.5 | Per-device background budgets, dirty-age limits, gradual throttling and bounded reclaim writeback | Complete |
| V15.6 | Selective full/data-only synchronization, required metadata closure, device fencing and writeback-error observation | Complete |
| V15.7 | Functional/failure/crash qualification and pinned Linux ext2 plus ext4-on-ext2 comparisons | Complete: profiling, matched NVMe peers and VM recovery/failure qualification |

AHCI NCQ/larger transport requests follow the buffering changes. Delayed allocation
and journaling are separate projects. Each stage must keep explicit synchronization
correct during migration; no stage may temporarily defer metadata that fsync cannot
find. The V15.1 contract lists the required acceptance cases and current assumptions.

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

## Approved continuation: reusable filesystem/VM performance (V9--V14)

Keep format-specific mapping, allocation, directory structures and persistence
rules in each filesystem. Extend existing file_pages::Source/Domain, cache::Object
and block interfaces rather than introducing another writable cache. Common code
owns canonical residency, mapping revocation, range retirement, readahead,
writeback scheduling, dirty budgets, completion and error propagation.

Range mappings describe logical offset/length, holes or stored data, backing
identity/offset and a lease or version. Preparation/completion must handle short
writes, failed copies and unused allocation. Keep page-I/O backends available for
compressed, remote or userspace filesystems that cannot expose physical mappings.
Filesystem-specific persistence eligibility remains explicit: a generic scheduler
is not a journal and must not silently weaken crash guarantees.

| Stage | Work and acceptance |
| --- | --- |
| V9 | Common range-retirement contract; bounded bulk ext2 truncate/delete with resumable traversal, aggregated bitmap/count updates and safe storage reuse. Measure unlink, last close and truncate separately, including ISO-sized files, fragmentation, sparse files and open/mapped-unlinked lifetime. |
| V10 | Range mapping/write preparation; persistent ext2 reservation windows, run allocation, group locality and reduced operation-staging overhead. Reservations remain in-memory, not delayed allocation. |
| V11 | Generic dirty indexes, per-device scheduling/throttling and dependency completion; ext2 supplies metadata ordering. Scope fsync to required data/metadata dependencies. Explicitly review persistence/recovery semantics before deferring additional metadata. |
| V12 | Common logical-stream readahead, direct canonical-page fills, bounded asynchronous multi-request I/O and mapping revalidation/cancellation. |
| V13 | Dynamic cache descriptors, pressure-driven budgets, sharded indexes, hot/cold replacement/refault measurement and reclaimable inode/dentry caches. Preserve pinned memory and emergency progress reserves. |
| V14 | Narrow measured domain-lock bottlenecks; qualify independent files/groups and matched Linux/FreeBSD workloads. |

FAT32 is the second real consumer of applicable generic interfaces. Synthetic
backends cover holes, stale mappings, failure and cancellation without baking ext2
assumptions into VM. Retain 4-KiB pages initially. Background orphan reclamation,
swap, journaling and arbitrary imported linear-directory conversion are separate
projects; synchronous bounded reclamation must first become efficient.

Expose useful native sysctl controls for reclamation batches/yield budgets,
allocation reservations, readahead, cache budgets, dirty age/limits and writeback.
Document scope, units, bounds, defaults and application boundaries. Changes must
preserve reservations, pins and correctness; use quiescence where necessary.
No Linux naming/ABI compatibility is required. Capture effective settings with
benchmarks and distinguish buffered acceptance from completion through fsync.

Qualification: exact bytes, independent e2fsck/fsck.fat, full/fragmented images,
failed preparation/publication, cache pressure, mmap/truncate races and lifecycle
checks. Measure CPU time, request sizes/counts, flushes, mapping/bitmap walks and
lock waits, not elapsed time alone. Run performance VMs sequentially with verified
affinity and no concurrent builds/stress; VM/wait changes retain required hardware,
AUTO and masked service profiles. Keep functional and native-performance claims
separate. Preserve unrelated user data/images.

References: Linux v6.12 fs/ext2/{inode,balloc,ialloc}.c and mm/{readahead,page-writeback}.c;
FreeBSD releng/14.2 sys/fs/ext2fs/{ext2_inode,ext2_alloc,ext2_vnops}.c;
https://docs.kernel.org/filesystems/iomap/design.html and
https://docs.freebsd.org/en/books/arch-handbook/vm/ . Pin commits/checksums and
retain applicable licenses/notices before importing code. GPLv2-only imports
remain GPLv2-only; a combined distribution can use GPLv2, not automatically later
versions. Review FreeBSD licenses per file. Adapt bounded ext2 algorithms; implement
VM techniques against Tunix ownership rather than importing entire VM subsystems.

### V9 implementation and qualification

Common Source::retire_range retires page-index intervals under filesystem/domain
admission while preserving unaffected pages. Ext2 and FAT32 truncate use it;
synthetic tests cover holes, retained neighbors, overflow and pinned refusal.
Final unlinked inode destruction can abandon dirty canonical bytes only after all
observers/mappings are gone. Failed/pinned/frozen/in-flight state still refuses
retirement. Ordinary truncate keeps conservative dirty-data flushing because a
failed metadata edit can leave the old file observable; it does not sacrifice
those bytes for speed.

Ext2 truncate/drop use compact retired runs, consolidated staged bitmap/count
updates and a descending logical cursor across durable batches. Scratch headroom
reserves space for tree unwind and inode publication. A transport scheduling
checkpoint follows every committed batch. fs.ext2.reclaim_blocks (1--4096,
default 4096) is sampled once per VFS operation; fragmentation/scratch can shorten
a batch, and newly empty ancestors can add up to three retirements on unwind.
No asynchronous orphan queue, new disk format or weaker flush contract is added.

The 256-block deterministic test compares target 1/48/4096; target 48 reduces
257 fences to 7, and 4096 reduces them further. Explicit large tests create and
unlink a fully allocated 4-GiB file on disposable 6-GiB ext2 images. Sequential
allocation requires 258 fences; interleaving 4-KiB neighbor allocations requires
1113. Neighbor bytes and independent e2fsck pass. Their RAM-backed host fence
callbacks count barriers without performing device flushes; host elapsed results
are not hardware/QEMU deletion timings. Live indexed ext2/FAT32 persistence tests
and required/AUTO/masked service profiles qualify integration separately.

Commands: test-ext2-reclaim-large, test-ext2-reclaim-fragmented,
test-ext2-mutation, test-ext2-concurrency, test-ext2-index, test-ext2-write-uefi,
test-fat32-write-uefi and test-service-execution. Artifacts remain under BUILD_DIR.
The pinned two-vCPU AHCI guest measured 4-GiB unlink at 0.282 s;
creation/fsync took 29.94 s. See storage-benchmark.md for the separate
virtual-device evidence. Native-device latency qualification remains separate.

The separate lifecycle functional runner qualifies open-unlink/final-close and
truncate timing modes; its times are not pinned performance comparisons. The
4-GiB guest's old per-byte Python verifier was stopped after guest exit and clean
e2fsck once independent bulk verification passed for every retained file. Hashes
are in build/storage-v9-reclaim/independent-readback.json. The bulk verifier is
now regression-tested against an independent bytewise oracle and corruption.

### V10 implementation and qualification

Common range layout proofs and write preparation now serve ext2 and FAT32. Growth
retires affected pages rather than the whole inode cache. Ext2 uses mount-owned,
group-protected advisory windows, persistent inode group hints, contiguous data
run allocation and a bounded staged-page hash. `fs.ext2.reservation_blocks` selects
0–256 blocks, default 64. Allocation remains immediate and transactional; no new
crash/recovery policy or asynchronous allocation has been introduced.

The full host suite, mutation/concurrency/index tests, live indexed 1-KiB ext2
and FAT32 mapping/persistence, and required MWAITX/AUTO/masked service profiles
pass. Independent e2fsck/fsck.fat and exact readback qualify committed bytes.
Interleaved eight-block files have seven discontinuities with windows disabled
and none with 64/256-block windows. A sixteen-block write needs two allocation
group scans, including its indirect block. Tests cover unaligned seventeen-block
writes, low-space rollback and concurrent independent-session window use.

The pinned AHCI/KVM 4-GiB workload completes normally, including offline byte
verification: write+fsync 27.56--28.64 s, reads 13.44--13.88 s, unlink 0.260 s.
The earlier V9 sample was 29.33--29.94 s, 14.70--15.15 s and 0.282 s respectively;
this is a historical VM comparison, not a controlled Linux/FreeBSD or native-device
claim. Artifacts, effective controls and verified affinity are in build/storage-v10.
See ext2.md, vm-cache.md and storage-benchmark.md for contracts and evidence.
Writable-root UEFI reboot/shutdown/power-button tests and the pinned NVMe
8-MiB lifecycle workload also pass exact readback and e2fsck.
At the V10 checkpoint, metadata durability and domain lock scope had
not been weakened to obtain these results.


### V11 implementation and persistence review

Implemented allocation-free per-object dirty indexes, two-level device/object
background rotation, per-device aggregate dirty/credit admission and bounded
ordered range completion. New pages/versions survive older completions. The
runtime control vm.dirty_age_ms defaults to 100 ms (0–60000); pressure/explicit
sync bypass it. The worker remains single-threaded and existing domain locks
remain in place; parallel-device execution and narrower locking are not implied.

Ext2 and FAT32 regular-file fsync complete canonical data before their inode or
short-entry metadata range. Packed neighbors may flush incidentally. Full sync,
structural edits and clean power transitions still drain the filesystem, and
scoped completion never clears its global deferred generation.

Persistence review: no additional metadata is deferred. Existing synchronous
allocation/growth/namespace/security/free-space ordering stays intact. In-place
data and timestamps retain the already-approved buffering policy. New deferred
reachability would require a separate recovery/dependency review; neither the
common scheduler nor this stage introduces journaling or asynchronous orphan work.

The host suite, required MWAITX/AUTO/masked profiles and live indexed ext2 checks
pass. Cache tests cover scoped dirty retention, ordered refusal, redirty/new-page
races, shared-device credits, device fairness, age/pressure and reference recovery.
Live FAT32 and writable-root reboot/shutdown/button checks also pass. Pinned AHCI
4-GiB and NVMe 8-MiB workloads complete with exact persisted bytes, independent
e2fsck, verified affinity and cache counters. AHCI write+fsync is 28.17–28.52 s,
read/verify 13.30–13.51 s and unlink 0.264 s. This is effectively unchanged from
V10's sequential growth sample; the stage does not claim a major throughput gain.
Backend write requests remain 663217 over the same AHCI workload, consistent with
preserving allocation barriers. fsbench now records process CPU time as well as
wall time; asynchronous workers are not charged to that process. See
storage-benchmark.md for evidence and limits. Documentation builds without warnings.


### V12 implementation

Regular-file prediction now follows logical offsets per inode object. Ext2 and
FAT32 map bounded ranges directly into canonical page fills, without first
populating physical-cache copies. A common block helper validates and merges
up to 128 spans, submits up to four requests, and drains every accepted ticket
on partial failure. Drivers still own DMA staging. `vm.read_inflight` selects
1–4 outstanding reads; single-page fallback retains reserved progress credits.

Queued work carries a nonrecycled mapping generation. Ext2 supplies nonblocking
lifecycle/inode admission; the common domain gate protects both backends. Active
work holds these leases through completion, while queued/stale/contended work
can be dropped. Range publication is all-or-nothing. Demand-side preparation
can reclaim clean, unmapped residency before enqueueing a predicted window.
Workers never evict under range locks or force dirty writeback for headroom.
Dirty/mapped budgets can therefore suppress speculation. The V13/V14 sections
below describe subsequent residency and serialization changes.


Validation covers the full host suite, required MWAITX/AUTO/masked service
profiles, indexed 1-KiB ext2, FAT32, and writable-root reboot/shutdown/power-button
paths. Range tests cover partial submission, uncertain retirement, stale selected
jobs, refusal, reference recovery and retry without partial alias publication.
Pinned AHCI 4-GiB read/verify is 9.16–9.78 s versus V11's 13.30–13.51 s, with
write/unlink timings essentially unchanged and exact persisted bytes plus clean
e2fsck. Cache fills roughly halve; metadata write/fence counts are unchanged.
See storage-benchmark.md for counters, process-CPU interpretation and limits.

The pinned NVMe 8-MiB lifecycle workload also passes persisted-byte checks and
clean e2fsck. Doxygen built without warnings at this checkpoint.

### V13/V14 implementation

The generic cache grows stable descriptor chunks on demand, retains an eight-page
metadata reserve, and adjusts admission using free-memory pressure and bounded
runtime ceilings. Sixteen shards and 4096 buckets serve resident hits; global
membership/replacement transitions retain ordered coordination. Hot/cold aging
and a bounded nonowning refault history guide retirement. Descriptor metadata
retains its bounded high-water allocation until reboot; payload frames reclaim
independently. This is a soft admission policy, not swap or forced pin revocation.

Ext2/FAT32 prune cache-only names and clean unreferenced inodes on demand, outside
backend-held call sites. Roots, open descriptions, executable sources, mappings,
dirty data and failed backing retain ownership. FAT32's separate bounded ledger
preserves inode numbers across eviction/rename. The shrinker uses try-only
admission and drops final references after unlocking; it is not a background
registry of arbitrary filesystem shrinkers.

Ext2 resident file-data reads can share domain admission while retaining the
inode read lease. A miss drops shared admission and rechecks EOF under exclusive
admission before filling; tentative output never reaches userspace. Metadata
reads remain exclusive to avoid observing partial metadata publication. Alias
changes, fills, writeback and mapped retirement retain existing exclusion.
FAT32 keeps exclusive reads because its chain hints are mutable.

New runtime controls cover global cache/free-memory targets, inode/dentry cache
thresholds, shared ext2 reads and optional domain-wait profiling. Read-only
metrics expose descriptor allocation, evictions/refaults, shard hits, metadata
retirement and simultaneous domain readers. `docs/vm-cache.md` and
`docs/runtime-tuning.md` describe their contracts and limits.

The storage fixture now includes paired read-only fsbench runs. Disposable Linux
and FreeBSD guests execute the same program/workload with pinned vCPUs and retain
offline exact-byte and filesystem checks. Linux currently uses its ext4 driver
on ext2-format data; FreeBSD uses ext2fs. These comparisons preserve persistence
policy differences explicitly rather than weakening Tunix's metadata ordering.


V13/V14 qualification is complete. The full host suite includes budget-policy,
fsbench read/refusal/corruption checks and independent ext2 allocation-group
commit overlap. Production kernel tests cover descriptor OOM with unchanged
admission, frame release, sharded resident hits, hot/cold refault aging, concurrent
shared readers, failed fills, ownership epochs and retained failure. Required
MWAITX, AUTO and masked service profiles pass. Indexed 1-KiB ext2 and FAT32 UEFI
runs include explicit 32-page mmap pressure, metadata pruning, retained paths and
stable inode identity, followed by independent filesystem checks. Writable-root
UEFI reboot/shutdown/power-button regressions pass. The final NVMe lifecycle
workload passes persisted-byte verification and e2fsck as transport coverage.
Doxygen builds with zero warnings.

Final AHCI 4-GiB samples are 27.126--27.416 s write+fsync,
9.179--9.641 s read/verify and 0.265 s unlink. Matched Linux/FreeBSD 4-GiB
workloads are substantially faster; docs/storage-benchmark.md records both
results, CPU attribution, cache-fitting controls and durability differences.
The shared-reader fixture lowers measured domain waiting but does not establish
higher application throughput, and oversubscribed working sets can regress.
No bare-metal, journaling/recovery redesign, parallel cold fills or unbounded
resource admission is implied. Intermediate disk images/traces were removed;
concise transcripts, checks, metrics and final evidence remain under build/.

### V15.2 implementation

Ext2 enables `Writer::defer_metadata` by default and publishes prepared data and
metadata under one gate, without automatic fences between allocation batches.
`FS_SYNC=1` and explicit synchronous writes retain persistence requests. Namespace,
attribute, truncate and orphan-drop wrappers no longer add redundant syncs.
Mount-open unclean marking and clean-close ordering remain explicit boundaries.

The first dependency representation is deliberately coarse: buffered ext2 sets
`Domain::metadata_dependencies`, so regular-file sync covers all canonical file
data and physical metadata. Mapped sync already drains the domain. Narrow
allocation/inode dependency tracking and full/data-only intent remain V15.6 work.
FAT32's structural policy remains unchanged. Current ownership transitions,
pressure and background batches still issue fences; V15.4/V15.5 address those.

Host fixtures use separate live/stable images, proving buffered create/growth/
rename/privilege stripping, explicit sync, synchronous writes and delayed failure.
The buffered concurrency variant checks allocation groups, packed records, counts
and shared poison. Independent e2fsck checks the final stable images. Kernel mmap
coverage caught and fixed a fill-inside-publication lock recursion by pinning the
canonical page before taking publication credits. Persistence fixtures now sync
parent directories; fsbench syncs truncate and final namespace changes outside
its operation timing. No new on-disk format or journal is introduced.

V15.2 qualification passes: full host suite; buffered and synchronous mutation
fixtures with stable snapshots and e2fsck at 1/2/4-KiB blocks and the 128-byte
inode fixture; both concurrency modes; indexed AHCI/AMD-Vi UEFI 1-KiB ext2;
indexed NVMe/AMD-Vi UEFI 4-KiB ext2; FAT32 UEFI regression; ext2-root reboot,
shutdown and power-button paths; required MWAITX/AUTO/masked-PAUSE service runs;
and FS_SYNC=1 AHCI/VT-d BIOS 4-KiB ext2. Doxygen builds without warnings.

The pinned 160-MiB AHCI profile exceeds the cache budget and passes exact offline
bytes and e2fsck after create/overwrite/reclaim and concurrent-file cases. Its
single diagnostic sample is 0.541 s create+fsync, 2.256 s overwrite+fsync and
0.281 s first unverified read. This is not a matched before/after performance
claim or a 4-GiB extrapolation. Evidence is under `build/v15-2-storage`; validation
logs use `build/v15-2-*.log`. Per-page canonical writes and ownership/pressure
fences still limit overwrite; V15.3--V15.6 remain necessary.


### V15.3 implementation

Ext2 opts into the generic no-read preparation contract for full logical pages.
Complete filesystem blocks stage replacement bytes without fetching old data;
fully covered aligned physical pages merge their 1/2-KiB block publications.
Partial blocks and packed metadata keep their preservation/record-merge paths.
The shared cache uses the existing GPR-only optimized RAM-copy helper.

After commit and size/layout publication, buffered ext2 promotes already-resident
physical bytes into dirty canonical inode pages. Alias publication transfers
sector ownership; fully covered physical shadows retire without a second dirty
charge. Existing canonical pages and shared mappings keep their identity; private
COW pages retain private bytes. Promotion uses separate bounded domain scratch
and no physical contents lease across reservation. Full budgets, missing physical
residency and allocation refusal retain physical-cache ownership. It does not
force managed inode-page eviction or read old data just to promote, and it is not
a zero-copy path. Cache allocation may reuse clean physical-cache slots; dirty
reservation may still invoke writeback under pressure.
Synchronous writes skip post-drain promotion.

The mutation fixture refuses old-data reads to prove full-block replacement,
requires them for partial writes, and injects later inode-preparation failure to
check unchanged bytes. Boot cache tests prove skipped full-page fills and two
partial boundary fills. Live tests cover failed user copies, accepted short-write
prefixes, shared/private mmap replacement, sparse growth, EOF and explicit sync.
See [the benchmark report](storage-benchmark.md#v153-buffered-write-preparation)
for validation and measurements. Canonical writeback still submits one page at a
time; background/pressure fencing and precise synchronization remain V15.4--V15.6.

### V15.4/V15.5 implementation

Canonical writes map up to sixteen pages into checked physical slices, zero EOF
padding, and gather adjacent slices into requests of at most 64 KiB. The common
block helper submits up to four requests before waiting, using existing prepaid
writeback credits and driver snapshots. A busy partial admission drains its
accepted prefix and retries only the unsubmitted suffix. Every accepted ticket
is retired on errors too; uncertain DMA retains driver backing. No-effect EAGAIN
is forbidden after any write was accepted. Callbacks keep domain/contents leases
until return; this does not introduce detached completion or parallel layout
mutation. Contiguous 64-KiB batches need one request; fragmented plans can overlap.

Qualified backends distinguish completion-only writeback from explicit fenced
synchronization. Matching dirty versions can become clean after request retirement,
including before a device persistence fence. Reclaimed pages do not erase the
sync obligation: explicit sync always fences, even when no dirty entries remain.
Sticky errors still prevent silent reuse. Buffered ext2 retains its whole-mount
sync closure until V15.6; legacy backend callbacks retain fenced completion.

Pressure writes use bounded completion batches instead of whole-mount fsync.
Domain progress rotates physical and inode owners. Reclaim completes only the
retiring page and its physical neighbors, preserving unrelated dirty pages.
Background selection rotates devices and their member objects with age eligibility
and a lower dirty watermark. Per-device limits count physical, child and reserved
pages; global progress headroom remains separate. Ext2 producers above the lower
watermark help one bounded batch and take a proportional delay outside publication/
domain leases. Runtime controls add write depth, background percent, device page
cap and maximum producer delay; existing age/writeback-budget controls remain.

Host tests cover gather/depth bounds, snapshot ownership, partial admission,
completion errors and retained uncertainty; pure policy tests sweep threshold
clamping and monotonic delay. Boot tests cover bounded/range completion, reclaimed
clean-page sync, redirtying during another page's completion and sticky fence
errors. Live geometry, mapped-file, power, service wait and fault profiles qualify
the integration. See [the benchmark report](storage-benchmark.md) for measured
results, evidence and limits. AHCI NCQ, detached completion, selective sync and
new per-open error sequences are not part of these two stages.

### V15.6 implementation

Full/data-only synchronization intent now travels from the syscall through VFS
and filesystem callbacks. Buffered ext2 records allocation, indirect, inode and
data publications in a 128-range coalesced physical dependency union per inode.
The union survives write completion/reclaim; selective sync drains that inode's
canonical data and physical dependencies before one final device fence. A
no-effect fence refusal retains the proof for retry. Unknown namespace/attribute
owners, overflow and retiring an inode with pending dependencies force full-domain
closure. Full closure also uses a single final fence and resets all ledgers only
on success. Shared physical pages may incidentally persist neighboring metadata.

`O_SYNC`/`O_DSYNC` synchronize the accepted prefix once per write call after
publication/group leases end. `MS_SYNC` uses the inode closure on buffered ext2.
Data-only mode includes required size/allocation/security metadata; timestamps
packed into the same inode are persisted too. FAT32 and `FS_SYNC=1` keep their
prior structural persistence policy. Directory sync remains a conservative full
mount drain; timestamp-only dirty tracking and finer namespace dependency graphs
are not claimed.

The physical cache publishes a residency-independent error sequence. Each open
file description snapshots it, and sync observes subsequent errors; dup/fork
aliases share the cursor while independent opens observe independently. Cursor
updates never regress under concurrent calls, and saturation reports persistently.
The current medium-wide error scope is conservative. Consuming an error cannot
repair permanent backend poison or permit uncertain DMA backing to be reused.

Validation includes randomized dependency unions and concurrent error cursors
under ASan/UBSan, real partition I/O that leaves a peer's data dirty, completed
but unfenced dependencies, retry/overflow/unknown-owner closure, live sparse and
multi-chunk data-only writes, duplicated descriptors and truncate, plus the
existing mapped-file/permission/persistence tests. Final host tests, the dedicated
partition I/O profile, indexed 1-/2-KiB AHCI and 4-KiB NVMe ext2, FAT32, `FS_SYNC=1`,
clean power control and required MWAITX/AUTO/masked service profiles pass. The
AHCI failure matrix also passes. Doxygen reports no warnings.

Final pinned 160-MiB and 4-GiB workloads pass independent byte checks and e2fsck,
with start/end affinity verification. The 4-GiB create/overwrite totals are
12.702/12.268 seconds: essentially unchanged throughput, despite whole-workload
ATA flushes falling from 154 to 24. Evidence and comparison limits are in
[the benchmark report](storage-benchmark.md). These V15.6 baseline runs predate
the V15.7 comparison and instrumentation below; native performance is not claimed.

The matched NVMe comparison is now complete; see the benchmark report. Its
4-GiB create/overwrite samples are 13.746/13.153 seconds versus AHCI's
12.702/12.268 seconds. At that baseline NVMe still used byte-copy loops; V15.7 below replaces them and
measures queue occupancy, completion/wakeup latency, shared-lock costs and worker
CPU before attributing the gap. Process system CPU from
fsbench excludes separate kernel driver/writeback workers. No driver optimization
or blk-mq-style redesign was included in these baseline runs.


### V15.7 complete (VM qualification and attribution)

NVMe staging now uses the existing GPR-only optimized RAM-copy helper. Its
indexed ext2 persistence regression passed before adding profiling; no separate
copy-only performance run was performed. Runtime `vm.storage_profile` enables
bounded per-CPU diagnostic counters, nested elapsed/current-thread CPU scopes,
NVMe submission occupancy and enqueue/completion latency distributions. Default
zero disables collection. The fixture snapshots only while all vCPUs are stopped.

The large fsbench profile separates create, overwrite and read passes into banks;
worker CPU is measured independently of application rusage. Nested inclusive
times must not be summed, and elapsed time across concurrent threads overlaps.
NVMe publication-to-observed-completion includes device, interrupt and worker
scheduling delays; it is not device latency alone. Submission depth is sampled,
not a time-weighted occupancy measure. Instrumented runs require uninstrumented
controls to quantify measurement overhead.

Compare sequential, identically pinned two-vCPU/1-GiB guests with matching images,
workload source and transport, preserving affinity, kernel hashes, traces, byte
verification and fsck. Linux's separate ext2 driver and ext4-on-ext2 must be
identified explicitly; the development host kernel only has the latter. FreeBSD
ext2fs remains a separate peer. Qualification passed the full host suite,
NVMe error/admission and AHCI containment matrices, indexed 1/2/4-KiB ext2,
FAT32, NVMe-root UEFI reboot/shutdown/button, and required MWAITX/AUTO/masked
service profiles. The unsynchronized VM-stop fixture preserved synchronized
baseline files before and after offline fsck repair; expected unsynced inode and
allocation-count inconsistencies were repaired. This is not physical power-loss
qualification. Doxygen has no warnings.

The disabled-profile NVMe control is 12.155/11.678 s for 4-GiB create/overwrite,
versus Linux ext2's 1.174/1.091 s and FreeBSD's 2.728/3.033 s. Detailed counters
identify 38.5 GiB of temporary mappings per write phase, about 600,000 shootdowns,
millions of repeated metadata validations and a physical-cache fallback that
keeps requests largely serial. Copies and final fsync are small contributors.
Instrumentation overhead, exact evidence and prioritized follow-ups are in the
report. Workspace/staging reuse, retained range mapping and a sustained canonical
writeback/transport pipeline are follow-ups, not silently implemented here.
Native hardware performance is separate and is not implied by these QEMU results.
