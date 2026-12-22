# Shared-memory resize and invalidation

Pageable memory files and named POSIX shared-memory objects support live
`ftruncate`. Named objects also support `shm_open(O_TRUNC)`, including mapped aliases, forked address spaces and retained
futex/event keys. Object identity and virtual-address reservations survive a size
change. Fixed native `tunix_shm_create` objects, SysV segments and protected
service/device mappings retain their existing contracts.

## Anonymous memory files

`memfd_create(name, flags)` returns a seekable read/write descriptor with zero
initial length. Its label may contain slashes and is limited to 249 bytes for
[Linux compatibility](https://man7.org/linux/man-pages/man2/memfd_create.2.html).
It creates no pathname. Close the descriptor after mapping or sending it with
`SCM_RIGHTS`. Surviving mappings and file references retain the object.

| Operation | Semantics |
| --- | --- |
| `MFD_CLOEXEC` | Install close-on-exec atomically. |
| `MFD_ALLOW_SEALING` | Start with an open seal set. Omitting the flag installs `F_SEAL_SEAL`. |
| `MFD_NOEXEC_SEAL` | Record the execution seal. All memory files are data-only. Executable memfds and explicit hugetlb reservations are unsupported. |
| `read`, `write`, `pread`, `pwrite` | Access the same slots as mappings. Holes read as zero. Writes extend the file subject to the caller's file-size limit. File-position reservations are shared across dup and fork. |
| `MAP_SHARED` | Publish writes directly in the object. `MAP_SHARED` with `MAP_ANONYMOUS` creates an unnamed fixed extent that survives fork. |
| `MAP_PRIVATE` | A memory file can supply private COW pages. Fork, restore and protection changes preserve COW. |
| `F_GET_SEALS`, `F_ADD_SEALS` | Query or monotonically add restrictions. The descriptor needs stat or seal authority respectively. |

[Seal semantics](https://man7.org/linux/man-pages/man2/F_ADD_SEALS.2const.html)
are object-wide, including after descriptor transfer.

| Seal | Effect |
| --- | --- |
| `F_SEAL_FUTURE_WRITE` | Reject descriptor writes and new writable shared admission. Previously admitted mappings retain their ceiling. |
| `F_SEAL_WRITE` | Also require all write-capable shared mappings to retire before adding the seal. Private copies stay writable. |
| `F_SEAL_GROW`, `F_SEAL_SHRINK` | Independently close each resizing direction. Use both with the write seal for immutable bytes and length. |
| `F_SEAL_SEAL` | Finalize the seal set. Subsequent additions return `EPERM`. |

The native `TU_SHM_SEAL_WRITE` on older non-memfd objects continues to
prevent resize. Its bit assignments differ from `fcntl` seals.

## Shared folios

Dense or explicitly advised pageable shared faults can allocate one aligned
run. Other mappings consult the object's slots under their existing striped
locks. Each slot retains an independently compressible page. Concurrent faults
keep the winner's identity, falling back to small pages on fragmentation.
The VM promotes contiguous aliases independently in each address space and
splits before truncation, protection changes and pageout. Explicit collapse
returns `EBUSY` when migration would require replacing shared slots.

`vm.thp.shared_pmd` counts large translations installed at fault time.
`vm.thp.shared_folios` counts batches serviced with smaller translations.
Wired hardware and transport objects keep their original page and quota rules.

## Application contract

- Named mappings may reserve ranges beyond current EOF. The logical extent
  follows the signed file-offset limit and each mapping fits its address space.
  Growing an object does not enlarge a mapping's VA range.
- Whole pages beyond EOF fault with `SIGBUS/BUS_ADRERR`. The last partial page
  remains page-accessible; x86 does not enforce byte-granular EOF protection.
- Retained bytes survive shrink. Growth exposes zero-filled bytes, including
  bytes previously written into page slack beyond the old EOF. Later application
  stores can change them normally; resize is not application synchronization.
- A backing-allocation fault reports `SIGBUS/BUS_OBJERR`. Unmapped/protected
  accesses retain their separate SIGSEGV behavior. Checked kernel copies return
  failure to the calling syscall (normally EFAULT); recoverable userspace copies
  retain their uncopied-byte-count ABI.
- Existing write authority, mapping-rights ceilings and seals still apply.
  Resize neither grants authority nor revokes descriptors.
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

Each shared region retains one membership in the object's address-space index.
The first mapping in a space allocates an index node. Fork enrolls the child,
splits reuse the existing membership, and final unmap removes the node. Nodes
hold weak space pointers to avoid a cycle through the space's backing objects.
Allocation failure leaves existing topology unchanged.

Closing publication prevents new spaces from joining during resize. Snapshot
scratch holds one pointer per distinct space. The resizer walks ordered keys,
holding the membership lock only for each lookup and reference acquisition.
It releases the lock before allocating, walking VM topology or dropping pins.
A failed pin skips a space already in final release. A disappearing member
cannot invalidate the numeric continuation key.

## Admission and transaction ordering

A sleeping per-object mutex serializes resize with seal changes. Pageable
growth from an aligned EOF can advance the generation and size immediately.
No existing alias or partial boundary page can expose those newly valid bytes.
For all other size changes the VM closes admission before walking aliases. Closing object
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
| Prepare | Serialize object; close new-space publication; capture/pin spaces; reserve growth quota for wired backing |
| Drain | Add Space admission counts; take each topology writer without holding object/index spinlocks |
| Invalidate | Remove affected resident and inactive PROT_NONE leaves; batch targeted shootdowns before releasing PTE frame references |
| Retire waits | Mark truncated keys under the object lock; notify futex/poll subscriptions outside VM topology/object locks |
| Boundary | With aliases drained, clear the partial-page suffix while retaining its frame for surviving word keys |
| Commit | Detach truncated page slots; publish extent; release retired pages and any wired shrink quota; reopen admission; wake retries; drop pins |

Both KPTI roots share the lower page tables. Existing active-CPU/shootdown rules
cover CPUs entering or leaving a space. Boundary pages are revoked for partial
shrink and partial growth. Even aligned changes drain admitted operations before
publishing the extent. Metadata locks never span allocation, topology waits
or shootdowns. No global VM resize lock or process-wide scan is introduced.

## Account and attachment lifetime

Each native wired shared object reserves its extent and object storage against
the system and creator real-UID page budgets. The first object for a UID
allocates an account record. Other objects owned by that UID share it, and the
last release removes it. Account allocation occurs outside the accounting lock.
The [wired budget controls](ipc.md#shared-backing-futex-identity-and-synchronization)
apply to both ordinary callers and signed services.
Pageable objects allocate sparse page slots on fault and use normal VM backing
and reclamation. Logical extent growth does not reserve physical data pages
or allocate a dense array of pointers.

POSIX shared-memory and semaphore names allocate entries as objects are
published. They accept 255 and 251 component bytes, respectively, matching
Linux's shared-memory directory and semaphore filename prefix. Tunix retains
its leading-slash name syntax. The libc semaphore cache also grows on demand
and reuses the mapping for the same backing identity across opens. Unlinking
withdraws the name independently of descriptors and mappings. Recreating the
name publishes a new identity.

System V segments are indexed by ID and key. Marking a segment for removal
immediately withdraws its key. Its ID remains visible while attachments retain
it, and is retired when the last one detaches. The backing must fit a signed file extent. A registered segment retains its
page credits until its ID retires.

| Control | Unit | Default |
| --- | --- | --- |
| `kern.sysv.shmmni` | Registered segments | 4,096 |
| `kern.sysv.shmmax` | Bytes per segment | `ULONG_MAX - 2^24` |
| `kern.sysv.shmall` | Pages across segments | `ULONG_MAX - 2^24` |

System V attachment records allocate per attached extent and are indexed in the
address space. Fork acquires a reference for each copied attachment. An error
unwinds the unpublished child and every acquired reference. Whole unmap,
`shmdt` and address-space teardown drop their attachment references. A partial
unmap still fails so a subsequent detach has one unambiguous extent to retire.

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
suite also runs these tests. The dedicated resize profile additionally forks
a process with 32,769 aliases, truncates the shared object in the child and
checks that both spaces lose access.

Bootstrap VM tests exercise metadata/snapshot OOM,
quota rollback, frame-pin retirement, sticky invalidation across regrowth,
index cleanup and exact invalidation/shootdown accounting. Account tests hold
96 distinct UIDs and check rollback and last-reference reclamation.

The SysV
userspace suite exercises 80 attachments to one segment through fork, partial
unmap rejection, exit and final segment retirement, and 75 concurrent segments
across five UIDs. The named-object suite holds 75 simultaneous semaphore
mappings across names created by five UIDs, checks the exact name boundaries
and reads a name ending immediately before an inaccessible page. Host
RegionIndex tests cover ordering, gaps, overflow and deletion with the extended Region layout.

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

Use `ftruncate` to resize a memory file. Use
[`mremap`](process-address-space.md#exact-placement-and-resizing) to move
or resize one ordinary mapping. Changing the mapping never enlarges the
backing object. For persistent writable mappings, see
[file cache ownership](vm-cache.md).

Service and DMA revocation, NUMA placement and CPU hotplug have separate
lifetime requirements. These resize tests cover AMD KVM. Physical Intel
PCID and WAITPKG coverage requires a separate run.
