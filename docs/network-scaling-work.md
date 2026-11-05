# N7 implementation checkpoints

N7 is not complete. N6 is complete; the checkpoints below separate qualified
functionality from the remaining N7 integration and performance work.

## Confirmed starting point

- Runtime started with two transport owners; the implementation now supports
  startup-fixed 1/2/4/8/16 owners with up to two interface owners. Distributed SYN
  handling now retains accepted children on their selected flow owner.
- NIC clients/drivers expose one RX/TX group; e1000e is the reviewed device.
  Multiqueue virtio-net needs a separate driver, reviewed PCI/IOMMU handoff,
  negotiation, queue lifecycle and isolation qualification. It is already part
  of the approved N7 scope, not an optional synthetic-benchmark substitute.
- The new native same-process affinity operation and pthread wrappers build on
  the existing live-reference scheduler handoff. Host vCPU pinning alone cannot
  establish guest-worker placement. Process-bound clock references remain
  observational and never become scheduling capabilities.
- Current host: Ryzen 9950X, 32 logical CPUs, KVM available, LLCs 0..7/16..23 and
  8..15/24..31. Same-LLC pair 1/2, split pair 1/9, SMT pair 1/17. Performance VMs
  run sequentially with no concurrent build; preserve actual placement evidence.

## Approved affinity policy

Implement an incarnation-checked native affinity API restricted initially to the
caller's own process/threads, with pthread_setaffinity_np/pthread_getaffinity_np
wrappers. A process has an immutable allowed-CPU ceiling (initially all online
CPUs); each thread chooses a nonempty subset. Fork/clone inherit the creator's
mask; exec retains it. Controlled service launches start within the ceiling.
Use existing task identity/pinning and scheduler handoff rules; do not expose raw
kernel-thread pointers or reuse clock-read permissions for mutation.

Future `taskset` policy, approved by the user: a UID may manage its own processes,
and root may manage any process. This is deferred, not implemented by the initial
same-process API. Specify real/effective/saved UID and credential-transition rules
before adding it; capability confinement and delegated CPU ceilings must remain
enforced. Explicit supervisor delegation is a separate bounded authority path.
Affinity limits eligible CPUs; it does not reserve exclusive execution resources.

## Implementation order

1. Startup-fixed owner IDs and counts; approved placement API.
2. Configurable 1/2/4/8/16 logical owners, explicit flow/fragment steering,
   distributed SYN handling and bounded queue/resource accounting. Eliminate
   established-traffic central admission/lookup bottlenecks.
3. Modern virtio-net driver and reviewed protected provider, negotiated queue
   groups/RSS and software fallback, mixed-driver/queue-count retirement tests.
4. Qualified hardware idle waits plus parking; fair batched notifications.
5. Pinned end-to-end NIC/stack/application benchmarks: throughput, connection
   rates, latency, CPU time, handoffs, occupancy/drops, timer lateness and memory.
   Measure same/split LLC and SMT; tune checksum/batch algorithms only on wins.
6. Full platform/service regression matrix, reproducible evidence and concise
   normal documentation. Do not claim N7 complete from host-only worker tests.

## Completed independent groundwork

`OwnerLayout` represents startup-fixed 1/2/4/8/16-owner encodings. `Tokens` retains
the two-owner default and existing IDs; invalid owner numbers now fail instead
of silently aliasing owner parity. Runtime dispatch now uses the selected encoding; this is functional multiworker
integration, not a scalability result.

`make -j32 test-network-owner-ids test-network-udp-server test-network-tcp-server`
passed with ASan/UBSan. Tests cover invalid counts/IDs, boundary encodings,
legacy compatibility and concurrent unique allocation across all supported counts.
Evidence: `build/network-n7-owner-ids.log`.

## Affinity and runtime integration

`docs/thread-affinity.md` records the new same-process native operation and libc
wrappers. GET/SET use complete task identity with a pinned task lease. The process
ceiling is distinct from the per-thread mask; clone/fork inherit the creator mask
and exec preserves both. No public cross-process operation is implemented.
`test-userspace USER_TEST_CPU_PM=1` passed actual calling-thread and sleeping-peer
placement, stale identity/authority, invalid masks and fork/thread inheritance.
The final rerun also passed read-only SET requests, failed GET copyout and
mask/ceiling retention across exec.

`NETWORK_OWNERS=1|2|4|8|16` selects the signed runtime's startup owner count.
The default is two. Inter-owner SPSC lane matrices allocate only the selected
worker count; they never resize under traffic. One socket owner with two NICs
retains an extra I/O-only worker. Workers pin within the startup mask and verify
actual RDTSCP execution before readiness. A new runner check records complete
placement for both two-NIC and restarted one-NIC instances. `NIC_TEST_CPUS` selects
functional VM CPU count; these results do not establish host affinity or scaling.

AMD-Vi two-NIC production suites passed for 1/2/4/8 owners on two vCPUs. Evidence
is under `build/network-n7-results/owners*` and `build/network-n7-live-owners*.log`.
The 16-owner/16-vCPU AMD-Vi profile also passed, including complete placement
evidence for both service instances. The host suite and explicit MWAITX/AUTO/masked service profiles passed. Required
MWAITX recorded worker/dispatcher hardware attempts and zero PAUSE fallback. Dynamic lane
matrix ownership/closure, owner ID allocation and invalid layouts pass sanitizers.

## Established lookup sharding

TCP full-tuple publications now have separate seeded lookup shards. Established
traffic bypasses the port-reservation lock. Publication/removal uses port-before-
tuple ordering; a miss rechecks the tuple under that ordering before listener
fallback. This is structural concurrency groundwork, not measured throughput.
`test-network-tcp-directory` and `test-network-tcp-server` pass ASan/UBSan for
concurrent lookup/withdrawal, publication rollback and existing TCP offers.
Intel-VT-d 8-owner/8-vCPU live integration passed with both NICs, restart and
verified guest placement. The final AMD-Vi 16-owner/16-vCPU rerun also passed. Both include complete
placement records, two protected NICs, live UDP/TCP/direct I/O and restart.

The host suite exposed an existing fixed-attempt fairness assumption in
`media_gate_test`; the test now requires each contender to participate with a
30-second deadline rather than demanding fair admission within 20,000 attempts.
The full host rerun passed. No production media-gate behavior changed.

## Distributed SYN/accept and idle events

The listener admission ledger, full-tuple SYN steering and transactional remote
accept are implemented. See normal contracts in `docs/network-tcp.md`. Host
sanitizer tests cover concurrent global backlog accounting and close during SYN,
queued-child and committed-child phases. Four-owner AMD-Vi and eight-owner VT-d
BIOS tests passed; live counters recorded expansion away from the listener owner.
Evidence: `build/network-n7-distributed-*.log`.

Worker polling sleeps are replaced by private event/FD/deadline waits. Copied
commands, direct kicks, cross-owner queues, accept tickets and returned packet
credits wake through documented paths. Idle transport scans no longer kick the
driver. Four-owner AMD-Vi passed. A sixteen-owner VT-d/UEFI run exposed a direct
kick predating the dispatcher's first capture; scan requests now follow capture
before any park. Keep this regression in the final matrix. Current wake contracts
are in `docs/network-runtime.md`.

Remaining: segmented broker/FD capacity and multiplexed direct queue groups,
multiqueue virtio-net/provider qualification, pinned end-to-end performance
workloads and final platform matrix. N7 is still incomplete. Do not substitute
synthetic-only measurements or silently omit the protected multiqueue provider.

Current earlier evidence summary: `build/network-n7-qualification.json`; newer
runs are under `build/network-n7-results/` and `build/network-n7-events-*.log`.
Preserve the existing N6 contracts while completing the remaining N7 work.

## Queue backing and virtio groundwork

NIC lanes now use two backing objects grouped by write authority, preserving the
six-component mapping ABI. Never combine opposite-writer pages: ordinary shared
mapping growth must not expose another peer's writable fields. The reviewed
network UID budget is 512 objects, global backing count 1024, with existing byte
limits unchanged. Broker limits are 64 lanes/incarnation and 128 retained lanes.
The VT-d/UEFI 8-owner live fixture passed full 64-lane admission, excess refusal,
release/recovery and repeated failed-copyout rollback. AMD-Vi 16-owner traffic
also passed the new backing layout. See `docs/nic.md` for current contracts.

The event-loop correction passed VT-d/UEFI with 16 owners and AMD-Vi with one
owner/two NICs. Required MWAITX and AUTO service-execution profiles passed; these
qualify the existing helper/runtime contracts, not NIC throughput. Packet-pool
return callbacks now cover pin release, final publication withdrawal and close,
outside metadata locks. Runtime host tests and ThreadSanitizer passed.

Host-tested virtio groundwork, not yet connected to a live provider:

- `kernel/include/kernel/virtio_pci.hpp`: bounded modern capability parsing,
  notify-page separation, checked notify offsets and protected feature selection.
- `userspace/services/nic/virtio/split_queue.hpp`: split-ring publication,
  wrap/out-of-order completion, suppression/recheck and poison-on-corruption.
- `userspace/services/nic/virtio/pair.hpp`: owner-local RX/TX with private DMA
  buffers, 12-byte modern headers, software checksums, batched doorbells and RX
  snapshot-before-repost. Each pair uses 72 KiB with 16 RX and 16 TX slots.
- `test-virtio-pci`, `test-virtio-split-queue`, `test-virtio-pair` pass ASan/UBSan.

Reference: [OASIS virtio 1.3](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html),
sections 2.7, 4.1 and 5.1, checked against the maintained QEMU source. No code was
copied from that specification. Require VERSION_1, ACCESS_PLATFORM and MAC;
MQ requires CTRL_VQ. Leave checksum/GSO/hash offloads unnegotiated initially.

### Next integration constraints

The grant runtime now supports explicit BAR selection and kernel-owned MSI-X
register setup. Its arena admission remains limited to eight pages. Modern QEMU virtio uses BAR4/5 for modern configuration/notify,
BAR1 for MSI-X and needs a substantially larger arena for multiple pairs. Extend
these trusted provider boundaries explicitly; do not expose common config/reset
or MSI-X programming to userspace merely to reuse the existing mapping envelope.
Queue addresses/feature setup remain kernel-owned; notify pages and private DMA
backing are the driver-facing resources. Preserve complete resource claims,
requester isolation, interrupt remapping and uncertain-retirement quarantine.
Fenced DMA batches are implemented and qualified using smaller batch sizes on
e1000e. Large-arena virtio enrollment still needs live qualification.

QEMU derives max_queue_pairs from actual backend queues. The current socket
netdev is single-queue even with mq=on. Use an isolated multiqueue TAP fixture in
the same explicit `unshare -Urn` style as the existing Linux peer tests; it must
not modify host interfaces/routes. Record actual queue use, not only negotiation.
Per-interface ARP/fragment steering, queue-group enrollment, driver workers and
mixed e1000e/virtio retirement still need integration. Socket broker capacity and
multiplexed app queue groups, pinned NIC/stack/application benchmarks and final
regressions also remain. N7 is not complete.

Latest checkpoint: full host suite, masked-AUTO service execution and Doxygen
(zero warnings) passed after backing/capacity changes. Listener concurrency also
passed ThreadSanitizer. Virtio parser tests explicitly reject notify pages that
alias MSI-X table/PBA storage, including overlaps outside the capability's exact
byte range. Build evidence summary updated in `build/network-n7-qualification.json`.

## Protected-provider integration checkpoint

The shared grant runtime now uses `MessageRegisters` for kernel-owned destination
programming, masking and arming. The helper supports existing 64-bit MSI and a
single selected MSI-X entry, masks all unused entries at enrollment, rejects live
destination rewrites and verifies readback before allowing arm. Its MSI-X path
retains whole-function ownership; it is not a per-queue IRQ delegation ABI.
`test-device-message` covers width, masked publication and other-vector isolation.
Existing e1000e DMA/IRQ/restart traffic passed AMD-Vi BIOS and VT-d UEFI.

Provider register BAR index/width/prefetch policy is explicit. Normal and lab
mapping paths use its checked decoder, and grant admission finds the matching
claimed extent instead of assuming extents[0]. `test-device-provider-bar` checks
high addresses, reserved shape/alignment, upper-half BAR rejection and overflow.
MSI-X setup validates modern capability and notify layout, retains a kernel-only
BAR1 table mapping and selects vector zero. No current reviewed provider enables
that branch yet: it requires live virtio admission and retirement qualification.

DMA enrollment now fences bounded batches with BME disabled and CPU aliases inert.
Queue pressure/cancellation after acknowledged batches uses normal retirement;
unknown completion still retains backing. `DEVICE_DMA_BATCH_PAGES` defaults to 32;
1/2/4/8/16 are explicit smaller test/tuning values. AMD-Vi with two-page batches
and VT-d/UEFI with one-page batches passed the existing two-NIC/restart fixture.
The eight-page arena admission ceiling remains until large-arena virtio validation.
Evidence: `build/network-n7-message-*.log`, `build/network-n7-provider-*.log`,
`build/network-n7-batches-*.log` and `build/network-n7-provider-host.log`.
