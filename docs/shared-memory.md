# Shared-memory resize and invalidation

Named POSIX shared-memory objects support live `ftruncate` and
`shm_open(O_TRUNC)`, including mapped aliases, forked address spaces and retained
futex/event keys. Object identity and virtual-address reservations survive a size
change. Fixed native `tunix_shm_create` objects, SysV segments and protected
service/device mappings retain their existing contracts.

## Application contract

- Named mappings may reserve ranges beyond current EOF, up to the existing
  16-MiB object limit. Growing an object does not enlarge a mapping's VA range.
- Whole pages beyond EOF fault with `SIGBUS/BUS_ADRERR`. The last partial page
  remains page-accessible; x86 does not enforce byte-granular EOF protection.
- Retained bytes survive shrink. Growth exposes zero-filled bytes, including
  bytes previously written into page slack beyond the old EOF. Later application
  stores can change them normally; resize is not application synchronization.
- A backing-allocation fault reports `SIGBUS/BUS_OBJERR`. Unmapped/protected
  accesses retain their separate SIGSEGV behavior. Checked kernel copies return
  failure to the calling syscall (normally EFAULT); recoverable userspace copies
  retain their uncopied-byte-count ABI.
- Existing write authority, mapping-rights ceilings, seals and reserved-size
  quotas still apply. Resize neither grants authority nor revokes descriptors.
- Invalid lengths, quota exhaustion and metadata allocation failures precede
  destructive changes. Once invalidation begins, completion needs no allocation.
  The successful operation linearizes when the new extent is published.

Neither partial checked copies nor concurrent application reads/writes become
atomic transactions. Applications must coordinate logical data structure changes
separately. See [IPC](ipc.md), [checked copies](checked-copy.md) and
[native service contracts](native-services.md).

## Futex and event lifetime

Every key admitted on shared backing independently pins its physical frame and
object, including PRIVATE keys. PRIVATE wake identity remains Space/VA; shared
wake identity remains object/offset. Key metadata tracks truncation independently
of either identity.

Shrinking across any byte of a WAIT32/WAIT64 word permanently invalidates that
key and wakes its subscription with EFAULT. Whole retained words remain valid,
including words in the boundary page. Regrowth never reconnects invalidated keys
to replacement storage. Combined event/descriptor waits use the same invalidation
and notification path. Keys acquired before truncation but subscribed afterward
observe the sticky invalidation before parking.

A normal wake already claimed before invalidation wins. Otherwise invalidation
observed at subscription removal wins over timeout or signal; pending signals
remain pending. Release occurs after queue membership and callbacks quiesce,
with frame/object reclamation outside bucket locks. Indefinite waiters therefore
do not depend on a later application wake to notice truncation.

Truncating a live pthread synchronization object does not repair or reinitialize
it. Public mutex/condition/semaphore/RW waits stop retrying on EFAULT. The internal
void metadata-lock helper traps on terminal wait errors because it has no error
return channel; it does not spin forever on invalid storage. Application cleanup
may itself fault if it touches truncated synchronization bytes.

## Mapping index and space ownership

Each shared Region reserves an intrusive reverse-map record before publication.
Map, fork, split, coalesce, unmap and final teardown maintain the object-local
index. The limit is 65,536 records per object, including prepared split records;
capacity/metadata failures leave existing topology unchanged. Records borrow
Space pointers, avoiding an ownership cycle through Space-owned backing.

Snapshot capture pins only nonzero-reference spaces under membership exclusion.
Final Space release unlinks its records before freeing tables or Space storage;
failed pin attempts cannot resurrect it. Snapshot allocation and pin reclamation
run outside the membership spinlock. Snapshots sort/deduplicate pins outside IRQ
exclusion, so split regions do not cause repeated full walks of one space.
Geometry is read only under the owning topology lease, never from an unprotected
Region pointer. Snapshot scratch is bounded by the record limit (at most 512 KiB
of pointers on x86-64), plus the replacement frame array (at most 32 KiB).

## Admission and transaction ordering

A sleeping per-object mutex serializes resize with seal changes. Closing object
publication prevents new-space mappings and fork aliases from escaping the
snapshot. Failed admissions unwind and wait outside topology locks before retry.
Split records may still be prepared for a space already represented in the index.

The resizer adds a temporary admission count to each captured Space. Ordinary
VM guards acquire topology, recheck that count and, if blocked, release topology
before waiting. Previously admitted operations drain at the resizer's exclusive
topology lease. The resizer visits one space at a time using an explicit bypass;
concurrent resizers own independent counts and cannot reopen each other's barrier.
Fork holds its unpublished child's topology until table construction completes.

This pauses kernel VM operations throughout an affected address space for the
transaction, including accesses to unrelated mappings in that space. It does not
stop unrelated spaces or existing userspace accesses to retained pages. The
inactive-resize path adds an atomic admission check to existing VM guards; it
does not acquire an object-wide mutex on ordinary faults/copies. A future finer
range gate can reduce transient interference without changing the public ABI.

| Phase | Required ordering |
| --- | --- |
| Prepare | Serialize object; allocate frame array; close new-space publication; capture/pin spaces; reserve growth quota |
| Drain | Add Space admission counts; take each topology writer without holding object/index spinlocks |
| Invalidate | Remove affected resident and inactive PROT_NONE leaves; batch targeted shootdowns before releasing PTE frame references |
| Retire waits | Mark truncated keys under the object lock; notify futex/poll subscriptions outside VM topology/object locks |
| Boundary | With aliases drained, clear the partial-page suffix while retaining its frame for surviving word keys |
| Commit | Publish array/extent; release discarded frames and shrink quota; reopen publication/admission; wake retries; drop pins |

Both KPTI roots share the lower page tables. Existing active-CPU/shootdown rules
cover CPUs entering or leaving a space. Boundary pages are revoked for partial
shrink and partial growth; aligned growth still drains admitted operations before
replacing the frame array. Metadata locks never span allocation, topology waits
or shootdowns. No global VM resize lock or process-wide scan is introduced.

## Validation and reproduction

`make test-shared-resize` builds a separate production profile under
`build/shared-resize-test`: SELF_TESTS=0, SCHED_DEBUG=0, PERF_TESTS=0, with only the
focused named-memory userspace suite enabled. `test-shared-resize-uefi` adds OVMF.
Select CPU count with SHARED_RESIZE_CPUS; use USER_TEST_CPU_PM=1 on the MWAITX AMD
profile. Run VMs sequentially.

Coverage includes zero-length reservations, offset aliases, retained PROT_NONE,
SIGBUS code/address, kernel and recoverable copies, partial-page growth/shrink,
O_TRUNC, WAIT32/WAIT64/private/event invalidation, retained-word wake identity,
map/protect/unmap races, timeout/signal/wake competition and concurrent fork/exit. The regular `test-userspace`
suite also runs these tests. Bootstrap VM tests exercise metadata/snapshot OOM,
quota rollback, frame-pin retirement, sticky invalidation across regrowth,
index cleanup and exact invalidation/shootdown accounting. Host RegionIndex tests
cover ordering, gaps, overflow and deletion with the extended Region layout.

`make benchmark-shared-resize` measures resident kernel copies, mapping/first-fault/
unmap and live shrink/regrow across 1/16/256 pages and 1/2/4 spaces. It runs two
KVM vCPUs and records verified affinity. Defaults suit the 9950X: CPUs 1/2 and
helpers 0/8/16/24. Set SHARED_RESIZE_BENCH_VCPU_CPUS and
SHARED_RESIZE_BENCH_HELPER_CPUS for another host. Mode 2 (SHARED_RESIZE_BENCH_MODE)
runs only inactive-resize workloads for comparison against a pre-resize kernel;
mode 3 also measures live transactions. Refill/IPC coordination is outside each
resize sample. These are end-to-end VM timings, not isolated instruction costs.

## Recorded qualification (2026-11-03)

On the Ryzen 9 9950X, the focused production suite passed with 1, 4 and 16 KVM
vCPUs and with four-vCPU OVMF. The regular userspace suite, full host tests and
GPR audit passed. Required MWAITX service execution recorded 2,033 worker and
2,880 dispatcher hardware attempts with zero PAUSE fallbacks; AUTO and masked
fallback profiles passed independently. Production service-stream BIOS and UEFI
regressions passed. One stream UEFI attempt stalled before OVMF selected a boot
device; an identical retry passed. The new focused UEFI target explicitly supplies
512 MiB after its initial 128-MiB runner default proved insufficient for GRUB.

A paired baseline comparison used commit 1de9c8e with only the measurement harness
added, versus the resize implementation. Three boots per version were interleaved
on two vCPUs pinned to host CPUs 1/2, with helpers 0/8/16/24, validated common TSC
and verified affinity. Builds and other test VMs were stopped during measurements.
Median times across fifteen batches per version were:

| Inactive-resize workload | Baseline | Resize implementation | Change |
| --- | ---: | ---: | ---: |
| 4-KiB resident kernel copy through /dev/zero | 2.526 us | 2.562 us | +1.4% |
| Shared map, first fault and unmap | 2.943 us | 3.034 us | +3.1% |

These include syscall/VFS/VM work and code-layout effects, not solely the added
admission check. Live resize samples measure a shrink-to-zero/grow pair after
refilling all mappings; peers are parked during the measured interval. Median
microseconds per pair across three boots (32 pairs per sample):

| Resident pages per space | 1 space | 2 spaces | 4 spaces |
| --- | ---: | ---: | ---: |
| 1 | 3.87 | 4.38 | 5.60 |
| 16 | 5.87 | 7.64 | 10.28 |
| 256 | 70.89 | 86.05 | 124.18 |

The benchmark qualifies walking/reclamation cost for this workload; it is not a
measurement of worst-case active remote writers or saturated system latency.
Bootstrap assertions separately check targeted shootdown and removed-leaf counts.
An additional split-LLC screening run pinned vCPUs to 1/9. Its five-batch median
resident-copy times were 2.550/2.567 us (baseline/current), and mapping/fault/unmap
2.950/2.957 us. One boot per version is screening evidence, not a second repeated
performance comparison.

Raw logs, verified affinity reports, baseline harness patch, image hashes and
summary JSON are retained in build/shared-resize-results. This is AMD/KVM
qualification, not physical Intel PCID/WAITPKG coverage.

## Scope boundaries

This implements object-backed shared memory. Persistent file-backed writable
mappings, mremap, general service/DMA revocation, NUMA migration, CPU hotplug and
a general VM overcommit/OOM policy remain separate work. Timing and hardware-wait
qualification must name the tested host/profile; AMD results do not qualify Intel
PCID/WAITPKG or bare-metal behavior.
