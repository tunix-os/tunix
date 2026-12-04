# NIC shared notifications

NIC data queues use shared directional notifications by default. `SETUP` requests
`shared_notifications` on the TX lane; RX completions and credit returns use the
same connection's bell. `NIC_SHARED_EVENTS=0` selects copied one-byte hints for
explicit comparisons. Control RPCs, authenticated queue identity, DMA ownership,
completion ledgers and retirement proofs are unchanged.

## State and write authority

The existing SQ producer and consumer pages each have two spare cache lines after
the 64-byte cursor. One holds a publication sequence, the other a wait-arm ticket.
The network owner writes only its SQ producer page; the driver writes only its SQ
consumer page. Each maps the other's page read-only. There are no new backing
objects, mappings, transferable FDs or device grants. The six queue components
still use two kernel-created backing objects grouped by write owner.

One logical worker owns each endpoint, regardless of CPU migration. Sequence
changes are hints to rescan both SQ/CQ lanes, never request counts or completion
proofs. The existing ring geometry, identity and private ledgers validate work.
A peer cannot modify another NIC's bell or the worker's private aggregate event.

## Publication and parking

Capture notification sequences **before** checking any work predicate, including configuration or recovery. Capturing after checking a phase can absorb its wake and strand an owner waiting for an ACK.

After release-publishing SQ entries, CQ entries or returned credits, advance the local sequence with sequentially consistent ordering. Read the peer's arm ticket and apply these rules:

| Ticket and wake result | Publisher action |
| --- | --- |
| Peer unarmed | Skip the syscall. |
| Fresh nonzero ticket | Wake the futex for this ticket. |
| Wake matched a waiter | Remember the exact ticket. Later publications can coalesce while it stays armed. |
| Zero matches or error | Leave the ticket eligible for retry on the next publication. A zero-match wake can race enrollment after the consumer captured the sequence. |

A delayed publisher must not read a newer ticket after completing an old
wake and mark it notified accidentally.

Before kernel parking, the consumer publishes a fresh nonzero ticket in its own
page. The kernel subscribes and rechecks every captured sequence. Either a producer
precedes that recheck, or it observes the ticket and wakes. Tickets never recycle;
exhaustion fails instead of aliasing an earlier wait. Only the consumer disarms.
Publishing must finish, or control-lifetime loss must be observed. Do not
asynchronously cancel an owner inside publication; orderly shutdown joins it. Shared stores
alone do not wake kernel-parked tasks.

NIC loops may immediately rescan a changed event, including one observed during
the brief monitor phase, without a kernel entry. This internal fast-rescan mode
does not inspect control FDs on that return; callers must provide the bounded
busy checks below. Ordinary combined-wait callers always inspect FDs.

The helper briefly monitors an independent peer using the existing qualified
WAITPKG/MWAITX helper, then combines all predicates, control FDs and absolute
deadlines in [multi-event waiting](service-events.md). Private IRQ/worker events
retain separate writable state. A worker can monitor up to 127 directional NIC
events alongside its private predicate. Additional NICs use copied control
readiness. No bridge thread, service CPU pin, periodic idle
poll or new hardware-qualification policy is introduced.

## Control, shutdown and failure

Shared bells and copied control messages do not form one FIFO. A cancellation
fixture asserting an already-committed operation must first observe SQ admission;
a copied control arrival is not that proof. DRAIN still consumes a sealed SQ fence
and requires continued CQ consumption. A bell never substitutes for that fence,
ACK, DMA completion or grant retirement.

Idle waits always include control descriptors. Busy network owners additionally
inspect them every 64 bounded turns; driver loops force descriptor inspection
at least every 64 waits. Thus continuous events or traffic on another NIC cannot
indefinitely hide closure. Shared mode does not issue an empty recv per packet turn or carry
unsolicited copied hint records. Copied-mode peers retain the existing hint path.

Stop and join both queue users before closing either lane or releasing mappings.
The shared bell belongs to the connection through its TX lane; continuing an RX
user after TX CLOSE is not supported by this feature. Joining a CPU worker alone does not prove
DMA retirement. Uncertain requests, inaccessible peers and failed wake delivery
retain the existing unknown-outcome/whole-device retirement semantics. Mappings
remain pinned independently by each peer; a replacement cannot adopt old state.

## Validation

`test-directional-event` checks unarmed publication, coalescing after a matched
wake, rearming during a wake, and retry after an error or a zero-match wake. `test-network-nic-transport` runs
production transport fixtures in both modes. Live userspace tests qualify the
multi-word ABI, read-only aliases, readiness masks, admission/copyout cleanup,
rights, closure and real producer/park races. Required/AUTO/masked service tests
exercise hardware helpers independently of transport throughput.

Run the Intel/AMD, BIOS/UEFI, one/two-IOMMU NIC matrix, Linux/FreeBSD TCP peers
and copied-mode regression before accepting protocol changes. Performance runs
use unpinned services/drivers, verified host placement and sequential execution.
`net.profile_kicks` counts publication attempts; `net.profile_nic_wakes` counts
successful network-to-driver futex wake calls while profiling is enabled.

## November 9 qualification and measurements

Host transport tests passed in both modes, along with normal userspace,
required MWAITX/AUTO/masked service execution, all eight Intel/AMD × BIOS/UEFI ×
one/two-IOMMU NIC profiles, mixed multiqueue profiles and real Linux/FreeBSD TCP
peers. Required mode recorded hardware attempts with zero PAUSE fallback.
Repeated idle management queries qualify capture-before-configuration ordering.
The v1/v2 headers passed both C and C++ build checks.

All services/drivers remained scheduler-managed. Virtual runs used two pinned
host vCPUs; native runs used all four N100 CPUs. Timing runs were sequential,
with profiling disabled. Each sample transferred 64 MiB; file output includes
fsync. The virtual backend was e1000e/NAT with AHCI storage, and native storage
was NVMe. Fast clocks and ACK/window policy were unchanged between modes.

| Median seconds | Copied hints | Shared notices |
| --- | ---: | ---: |
| QEMU discard (two samples) | 2.045 | 1.908 |
| QEMU buffered ext2 | 2.222 | 2.039 |
| N100 discard (three samples) | 6.175 | 5.967 |
| N100 buffered ext2 | 6.067 | 5.983 |

Virtual gains were about 7–8%. Native differences were small relative to observed
Wi-Fi variation: the copied file samples include a 14.733-s receive-time outlier.
Fresh Linux discard medians were 2.668/2.619 s in the two native test phases.
This change does not close the native gap or establish its remaining cause.

Separate profiled native transfers recorded 54,682 publications and 32,894
copied hints in copied mode. Shared mode recorded 50,799 publications, zero
copied hints and 28,359 network-to-driver futex wake calls. These counters are
not a total syscall count: driver-to-network wakes and other service/broker
operations are separate. Wait counters count helper calls, including immediate
rescans, rather than kernel parks. They establish use/coalescing of the selected path,
not exclusive CPU time. Both boots qualified the common TSC; persisted hashes,
matching installed payloads, readonly fsck and fresh error-free logs passed.

Compact evidence lives in `build/nic-events-final.json`,
`build/nic-events-tail.json`, `build/httpget64-bells[-copied]/` and
`build/rtl8169/bells-{copied,shared}-native-20261109.json`. Bulk capture/disk and
transfer staging is disposable after verification. The wired single-queue IRQ and receive-batch measurements are in the
[RTL8168H driver report](rtl8169-receive.md#wired-n100-batch-and-loss-measurements).
