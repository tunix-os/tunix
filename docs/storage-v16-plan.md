# V16: modern buffered-storage architecture

Approved direction: align Tunix with modern range-based filesystem I/O and
multi-queue block design, without promising Linux-equivalent performance or
implementation maturity. VM, VFS, filesystems and block drivers remain in the
kernel. An io_uring-style userspace API is a later project, not part of V16.

The V15.7 baseline and measurement limits are in `storage-benchmark.md`.
A 4-GiB write cumulatively allocated 38.5 GiB of temporary mappings. Detailed
profiling attributed about 4.4 CPU-seconds to mapping allocation/release, including
roughly 600,000 shootdowns. Overwrite repeated millions of metadata validations;
large-file physical-cache fallback kept device work largely serial. These are
structural targets, not predicted additive wall-time savings.

| Stage | Scope | Acceptance |
| --- | --- | --- |
| V16.1 | Generic reusable scratch storage; ext2 transaction workspaces, VFS transfer buffers and ordinary block-driver staging | Warm temporary mapping/shootdown counts scale with concurrency and pool growth rather than bytes/syscalls; pressure can reclaim idle backing |
| V16.2 | Generic contiguous-range/hole mapping; ext2 retained indirect/bitmap references and generation-aware mapping reuse | Fewer metadata accesses per MiB; truncate, allocation/reuse and failed preparation invalidate the right state |
| V16.3 | Canonical inode-page buffered writes, including under pressure; range-oriented residency retirement | Large files retain the efficient path after exceeding cache capacity; remove superseded physical-to-inode promotion paths |
| V16.4 | Shared asynchronous cache writeback and readahead; completion-driven credit refill | Sustained outstanding work, fair progress and no drain-the-whole-batch bubbles; reserved reclaim resources remain available |
| V16.5 | CPU-local submission and queue-local NVMe state, distributed completion IRQs, negotiated larger requests and explicit DMA budgets | Useful queue occupancy and lower contention under concurrent workloads; validate hardware limits and IRQ/mapping lifetimes |
| V16.6 | Default tuning, removal of obsolete paths, documentation and broad qualification | Sequential pinned comparisons, concurrent/pressure tests and correct partial-I/O, mmap, error and recovery behavior |

AHCI shares generic improvements. NCQ is a separate backend extension after the
common pipeline works. Keep ext2 allocation/indirect-tree knowledge in ext2;
shared infrastructure owns buffers, residency, batching and completion. Prefer
range-oriented interfaces inspired by iomap and submission/completion principles
inspired by blk-mq, not a literal transplant of Linux's internal ABI.

## V16.1 implementation boundaries

Reusable buffers belong to operations and may survive sleep/migration. A cache
hit must not allocate new page tables; return to a pool is not a VM unmap. Bound
retained backing, reclaim only idle entries, and keep allocation/free outside pool
locks. Retain existing stack/prepaid fallbacks so reclamation cannot depend on
allocating the resources it needs to make progress. Expose retention limits and
hit/miss/backing observations through the existing runtime tuning interface.

For ext2, reuse raw transaction storage but reconstruct/reset operation ownership,
leases and bookkeeping on every borrow; do not preserve stale inode/source pointers.
Avoid unconditional clearing of unused private scratch arrays. Initialize every
byte that becomes visible to a user or device before publication. Preserve short
writes, failed preparation, shared mappings and block-reuse exclusion.

For drivers, staging stays owned through known completion and ticket retirement.
Timeout/uncertain DMA cannot return storage to a pool. Start with staging reuse;
zero-copy/pinned-page transport is not a prerequisite. General-purpose allocation
and arbitrary VM mappings retain their existing semantics.

## Validation and measurement

Each stage removes its superseded path after qualification, rather than leaving
permanent layers of workaround code. Run relevant host policy/error tests and
live ext2/FAT32/mmap/storage regressions. Memory/scheduler changes also require
required MWAITX, AUTO and masked service profiles on this host. Check idle trim,
OOM/fallback, concurrent borrowers, migration and cross-request data initialization.

Run performance VMs sequentially, with two vCPUs pinned to 9950X CPUs 1/2 and
helpers 0/8/16/24, without concurrent builds/stress. Preserve affinity, command,
image hashes, compact metrics and offline bytes/fsck. Compare profiling-disabled
160-MiB/4-GiB workloads; use separate instrumented runs for attribution and include
multi-file/concurrent/pressure cases. Never add nested inclusive CPU times or
concurrent worker wall times. Reuse the pinned Linux ext2/ext4-on-ext2 and FreeBSD
fixtures; repeat peers when comparison conditions change.

## Progress

V16.1 is complete: reusable storage, reclamation/fallback tests, driver and
filesystem regressions, service wait profiles, crash recovery, and separate
160-MiB/4-GiB controls plus attribution. See `storage-benchmark.md` for results
and limits.

V16.2 is complete: generation-scoped range/hole mapping, retained ext2 indirect
and bitmap references, invalidation/error tests, filesystem/service regressions
and sequential controls/attribution.

V16.3 is complete: prepared canonical writes replace physical promotion, bounded
residency retirement reuses descriptors, and sleepable physical-alias retirement
handles background writeback contention. Host, live filesystem/mmap/service,
32-page pressure and NVMe crash-recovery checks passed. Read mapping churn fell
sharply; normal-budget writes retain measurable ownership overhead, recorded in
`storage-benchmark.md`.

V16.4 is complete: one completion-driven block window serves canonical and
physical cache adapters, larger read/writeback batches use ordinary credits,
and prepaid slots preserve progress. Host, live filesystem/service and low-cache
checks passed; instrumented NVMe depth now reaches four. The reusable descriptor
pool matches the larger fill window.

V16.5 is complete: CPU-local submission lanes, queue-local NVMe ledgers and remote
completion IRQs, namespace-wide flush epochs, negotiated 256-KiB commands and
explicit DMA budgets. Qualification results are in `storage-benchmark.md`.
V16.6 is complete: grouped physical-page ownership retains subpage isolation,
obsolete promotion state is removed, and wider defaults passed a smaller-window
control. Host, live filesystem/service/device, crash and low-residency tests
passed. Sequential 160-MiB/4-GiB controls, separate attribution and fresh Linux/
FreeBSD comparisons are recorded in `storage-benchmark.md`. The remaining peer
gap is concentrated in per-page VM transitions and insufficient sustained read
overlap; V16 does not claim Linux-equivalent throughput or new native hardware
qualification.
