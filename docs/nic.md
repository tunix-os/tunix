# Userspace NIC drivers

The signed `nic-drv` implements reviewed Intel 82574L (`e1000e`) and modern
virtio-net queue backends. It owns private DMA descriptors, packet copies,
doorbells and completion processing; the kernel retains device configuration,
IOMMU/IRQ authority and whole-device retirement. ARP/IPv4/ICMP/UDP/TCP belong to
[network-srv](network-runtime.md), not the raw driver. Multiple independent
NIC service instances can serve one network service. The opt-in N100
`rtl8169-drv` uses the same signed image/framework with a separate whole-controller
policy; its hardware authority, firmware and pending native qualification are in
[Realtek bring-up](rtl8169.md).

Shared queue peers use [directional shared notifications](nic-notifications.md)
for data/credit hints; copied control RPCs retain setup and retirement authority.
The default needs no copied byte while its peer is unarmed. `NIC_SHARED_EVENTS=0`
retains the copied-hint comparison path.

## Ownership and authority

The signed `/usr/libexec/drivers/nic-drv` image has compiled role `TU_ROLE_NIC`, UID/GID 2,
endpoint `ethernet`, and the same controlled launch/directory replacement protocol
as EDU. Only init's active role can launch it. Ordinary exec does not grant the
role. The controlled launch inherits no ambient descriptors or environment; the
driver enters capability mode before publishing readiness. Its private endpoint
accepts UID-0 diagnostic clients with a connection directory and authenticated
network-role delegates. Each protocol checks its provider/queue identity and
increasing request sequences. Numeric UID 7 alone never grants network authority.

The e1000e profile reserves a 258-page DMA arena. Virtio reserves 72 KiB per
compiled queue pair plus a kernel-only control page. The remapper covers the
provider's validated IOVA range and allocates translation tables as mappings
are installed. Each instance owns one DMA
object and one remapped IRQ route. Boot enrollment allocates stable device state
from the eligible PCI inventory. Each active remapper has a separate fault worker.
The signed driver quota scales with enrolled NICs, with two retained instances
per device for restart. Device partitions are indexed by role and catalog epoch/record. Their
charges survive grant release until final process reclamation. Quarantine keeps
the resource charge and device binding unavailable. The normal interactive
launcher supplies one NIC. The multi-NIC fixture exercises two full driver
lifecycles. Its `--check-three-bindings` mode verifies three concurrent signed
driver launches on one remapper and a UDP round trip through its third link. The legacy experimental EDU manager does not enumerate or grant
NIC bindings.

The reviewed provider matches `8086:10d3`, class `020000`, revision 0. All four
assigned BAR extents are reserved before quiescence or probing. Generic firmware
root/bridge ownership, complete acquisition tokens, isolation groups, live ACS
checks and whole-unit IOMMU handoff still gate activation. The provider checks MSI-X
is disabled and uses one remapped MSI notification. It does not infer authority
from a PCI ID alone.

Userspace receives BAR0 offsets `0x2000..0x3fff`, containing RX/TX queue registers.
The kernel retains control/reset, NVM/flash, PHY/MDIO, MAC filters, PCI configuration,
MSI/MSI-X routing and other BARs. Queue registers allow arbitrary descriptor
addresses, but the IOMMU exposes only the grant's 258-page arena starting at IOVA `0x1000`.
Each direction has a page of 256 descriptors and a bank of 256 × 2048 bytes.
TX leaves one descriptor free to distinguish full from empty. An ordinary frame
uses one descriptor. A negotiated IPv4 TCP segmentation request uses a context
and a data descriptor and reserves consecutive DMA slots through completion.
One driver turn can ring a single doorbell for several submissions. The copied endpoint still submits one at a time. Memory
publication/consumption uses release/acquire fences; MMIO uses UC mappings.

The shared grant runtime now has a small trusted provider interface for interrupt
mask/ack/arm, posted-write readback, drain, sanitization and queue start. Device
providers do not replace lifecycle, group, authority or retirement checks. The
NIC drain disables queues and waits for the GIO master-disable acknowledgment;
reset and initialization happen in kernel thread context. IRQ hooks remain
nonblocking and GPR-only. CPU mapping retirement precedes drain and backing release
still requires completed DMA/interrupt invalidation and safe reuse. Failed proof
retains the grant and backing.

The shared receive path consumes a completed private DMA frame only when its
live consumer has posted an RX buffer. Temporary credit exhaustion leaves the
frame in the bounded hardware ring; it does not cause an avoidable software
drop. Finite hardware rings can still overflow under sustained pressure.
Absent/closing consumers drain and discard private frames, so peer loss does
not obstruct device retirement. TX completion processing remains independent.

## Raw protocol and initial limits

The bounded copied `SOCK_SEQPACKET` protocol is defined by
`userspace/services/nic/protocol.hpp`: a 32-byte little-endian header carries TNIC
magic, version 1, operation, service incarnation, request sequence, payload length
and error. Operations are INFO, TRANSMIT and RECEIVE. Replies echo operation,
incarnation and sequence. Malformed framing, stale identity or duplicate sequence
closes the connection. A new connection starts a new sequence domain; requests with
unknown outcomes are never automatically replayed.

INFO returns six MAC bytes and a two-byte maximum frame length. TRANSMIT accepts
60–1514 bytes including the Ethernet header but excluding FCS; RECEIVE returns
one such frame. Hardware adds/strips FCS. Successful TX means descriptor completion,
not acknowledgment by a remote peer. The raw owner can choose Ethernet addresses
and payloads; this is a driver-development interface, not network isolation policy.

One client is serviced at a time. TX/RX waits have a three-second deadline and also
observe the stop pipe. Invalid RX completion or uncertain TX exits the service;
kernel retirement owns cleanup. The copied path has no scatter/gather,
offload, VLAN/jumbo support, RSS/multiqueue, interrupt moderation tuning, packet
scheduler or performance claim. Blocking receive deliberately serializes this
minimal endpoint; future client concurrency should use explicit bounded queueing.

## Validation and qualification boundary

Run sequentially on two KVM vCPUs:

```
make -j2 test-nic
make -j2 test-nic-uefi
```

These explicit `NIC_LAB=1` profiles boot through BIOS or OVMF GRUB with live ACPI,
one EDU and one e1000e, full DMA translation and interrupt remapping.
`IOMMU_TEST_VENDOR=amd` selects AMD-Vi; the default remains Intel VT-d. Q35 is the
known test fixture, not a production discovery assumption. The runner uses a
connected local socket and QEMU's length-prefixed raw Ethernet transport; it opens
no TAP, user networking backend, host NIC or external network. Experimental
EtherType `0x88b5` frames exercise 60, 128, 512 and 1514-byte sizes. Each run observes
40 actual TX frames and supplies matching RX frames across ring wraparound,
graceful replacement and forced termination/replacement. It also checks endpoint
identity, denies authority on ordinary exec/fork, rejects stale/duplicate requests,
and waits for complete grant/arena reclamation. Serial, ACS readback and full frame
hex records remain under `build/nic/results`. `test-nic-protocol` runs the production
decoder under ASan/UBSan and is part of `make test`.

This qualifies the QEMU model and tunix lifecycle, **not physical NIC takeover**.
Physical PHY/NVM differences, reset timing, management/sideband ownership, firmware
handoff and PCIe posted-write/completion behavior need hardware qualification before
physical assignment. Both emulated backends passed BIOS/UEFI traffic and restart
checks; see [AMD validation](amd-validation.md). Normal boot now acquires reviewed virtual NICs and starts the signed service
without EDU or laboratory transaction code. Physical NICs remain gated.

Register semantics follow Intel's original [82574 datasheet, 317694](https://www.versalogic.com/wp-content/themes/vsl-new/assets/resources/support/leopard/Intel_82574_GbE_Controller_Datasheet.pdf)
(sections 3.1.3.10, 4.6 and 10.2; manufacturer-hosted copy) and the maintained
QEMU checkout's `hw/net/e1000e.c`, `e1000e_core.c` and `e1000x_regs.h`.


The provider integration also passed the full host suite, GPR instruction audit,
EDU BIOS/OVMF execution, live queue-pressure recovery, busy-device retirement and
role-budget quarantine tests. The queue-pressure injection is restricted to its
explicit manager fixture; ordinary controlled services use normal admission even
in that diagnostic image. Pinned service checks covered required WAITPKG on
BIOS/OVMF, AUTO and WAITPKG-masked fallback; raw records are retained in
`build/nic-regression`. These are functional results, not performance measurements.


## Normal startup

`make run` and `make run-uefi` now include one e1000e behind an ACS-enabled port
when IOMMU emulation is enabled. The launcher stops the VM before firmware, sets
and verifies ACS through the explicit Q35 fixture, then resumes it. Readbacks go
to `BUILD_DIR/normal-nic-acs.json`. The default backend is an isolated virtual hub:
no TAP, NAT or host interface. `QEMU_NIC=0` omits it. Debug targets retain the
initial stop after setup. Missing/refused hardware leaves ordinary boot usable.

The kernel consumes the same reviewed acquisition, group and whole-unit handoff
proofs in the normal boot path. DMA domains enroll before AMD interrupt-source
tables are published. The shared grant runtime owns attributed fault intake and
retirement; engines without grant bindings retain fail-stop fault handling.
Normal userspace receives no legacy manager descriptor. Init retains supervision,
launches only the verified NIC role, and handles its death without an automatic
restart loop. The shell inherits a private connection directory at FD 3, named
by `TUNIX_ETHERNET_FD`; it receives no device or publication authority. Run
`nic-info` to query MAC/frame size through that connection. The tool validates
kernel peer identity, service incarnation and reply framing with a bounded wait.

`test-nic-boot` and its UEFI variant exercise 40 real TX/RX frames and graceful/
forced replacement through normal boot-owned engines, then require normal service
startup and the interactive prompt. `test-nic-production` and its UEFI variant
boot with all lab/test modes disabled and execute `nic-info` from Bash through
PS/2 input. Use `IOMMU_TEST_VENDOR=amd` or `intel` and run VMs sequentially.

## Protected shared transport

Init launches signed `network-srv` (role 8, UID/GID 7) with its NIC scopes
through `START_NETWORK`. Each admitted queue pair has one network owner and
one driver owner. Each NIC retains a separate driver process, DMA domain and
private arena. Without an admitted NIC the network service provides loopback.

TX and RX SQ/CQ depth is negotiated separately. Drivers and clients allocate
private ledgers to the enrolled geometry. The network owner funds packet storage
in banks as demand grows; hardware descriptor depth is device-specific. Ring and cancellation
records are defined in `userspace/services/network/nic_contract.hpp`; the reusable
client, mappings and owner ledger live beside it. Driver control/packet dispatch
is in `userspace/services/nic/shared.hpp`. No per-packet allocation or central
cross-interface packet lock is used. Registration and enrollment are fallible,
bounded setup operations, outside the packet loop.

### Enrollment and mapping lifetime

`TU_SERVICE_NIC_QUEUE` creates two zeroed backing objects per lane, grouped by
write authority. Six component mappings expose SQ records/producer/consumer and
CQ records/producer/consumer at the existing ABI addresses. The kernel assigns a nonrecycled bundle identity and binds it to exact network/driver
process incarnations and image epochs. CREATE requires the delegated NIC scope;
ATTACH requires a matching kernel-authenticated accepted transport. A packet ID,
PID, UID, or foreign NIC's bundle ID cannot authorize attachment. SETUP references
this admitted bundle and transfers no descriptors.

Each side receives ordinary shared mappings with immutable access ceilings:
network writes SQ records/producer and CQ consumer; driver writes the other
components. Every page within one backing has the same writer, so even a grown
alias cannot reach fields belonging to the opposite writer. No object FDs are exported, so the other side cannot create writable
aliases. `mprotect` cannot raise these ceilings or add execution. Buffer objects
are separate. The driver accepts fixed native shared objects funded by the wired
backing budget whose byte extents fit the 32-bit mapping result. It verifies
bounds and rights and rejects overlapping registrations, including aliases across
lanes. TX handles are attenuated to read-only mapping authority before transfer.
Resizable named/SysV memory is not admitted as a registered packet object.

The broker allocates bundle records on queue creation. It indexes live
identities and their open peers, so exec and exit visit the departing peer's
own bundles. Admission charges the queue objects to the
[wired shared-memory page budgets](ipc.md#shared-backing-futex-identity-and-synchronization).
Mappings and retained peers keep their backing charged independently of live
queue count.

Mapping references pin backing independently of broker references. RELEASE or
peer death cannot free pages underneath a surviving mapping. Exec and exit
withdraw the departing peer's membership. An unattached bundle retires when
either side closes. An attached bundle retires when both sides close. Old
identities never attach to replacements.
Failed exports unwind their aliases, checking backing identity under the VM
transaction before unmapping so unrelated replacements are preserved. These NIC
mappings are not terminal-style inert-VA bindings: their single local owner must
stop/join its users before unmapping. Abandonment closes the control connection,
releases local aliases and never fabricates completion or replays unknown work.
Peer aliases retain backing and quota charges until the peer retires them/exits.

### Packet/control progress and retirement

The authenticated seqpacket connection carries SETUP, REGISTER/UNREGISTER, CANCEL,
DRAIN, CLOSE and typed statistics. Packet bytes travel through registered shared
storage. One-byte scan hints coalesce notifications; the driver scans bounded
work before parking on control/IRQ/stop readiness. A full notification channel
already contains a wakeup. Deferred DRAIN continues accepting hints so CQ credit
returns can wake it; callers must keep draining completions while waiting.

The owner privately snapshots and validates SQEs/cursors. It reserves a terminal
CQ credit before admission, never overwrites unread CQEs, and returns buffers only
through terminal results/confirmed whole-queue retirement. Queued cancellation
produces ECANCELED; committed TX returns EALREADY and completes normally or with
its actual hardware error. TX completion is not remote delivery. DRAIN seals its
exact published fence and waits for terminal results to be consumed. CLOSE cancels
uncommitted work and waits for outstanding private TX descriptors before releasing
CPU mappings. Unknown framing/cursors or uncertain hardware completion exits the
driver and invokes the existing kernel grant-retirement/quarantine path.

RX credit starvation retains completed private frames while TX/control continue;
absent/closing lanes drain and count drops. Bounded batches prevent an RX flood
from monopolizing the owner. TX copies into the private DMA
arena before commitment; RX copies out after validated hardware completion.
Shared packet pages are never directly exposed to NIC DMA. Native SIMD memcpy
selection remains available for userspace copies. Zero-copy DMA, offloads,
multiqueue/RSS, adaptive moderation and measured throughput tuning are later work.

### Delegation and replacement

`START_NETWORK` accepts only original NIC supervisor scopes owned by the active
init supervisor. Duplicate device identities, including aliased handles, fail.
Startup FDs are publication/stop/ready at 3/4/5 and contiguous NIC scopes from FD 6.
The scopes are process/image-bound, nontransferable and mandatory CLOEXEC; they
provide lookup, not publication, restart, re-delegation, PCI, MMIO or DMA authority.
Network threads are supported; fork/cross-process VM or file-table sharing is not.

Delegated connect requires nonblocking setup, with image-gated endpoint publication.
`TUNIX_SO_SERVICE_PEER` reports immutable role/incarnation/image/provider metadata.
A network supervisor connection has the distinct SUPERVISOR flag and authenticated
init identity. Both kinds of protected transport are nontransferable/CLOEXEC.
Private supervisor requests cannot be authenticated by UID alone.

A supervisor directory retains the device's catalog epoch/record. RESTART_DEVICE
can choose only that binding after current isolation and retirement checks, even
when another NIC is free. Per-device instance charges survive grant release until
final process reclamation, preventing one failed card from consuming its peer's
replacement slots. Delegated snapshots stay bound to the old provider; they never
follow the supervisor's replacement automatically.

`DELEGATE_NIC` / `tunix_service_delegate_nic` explicitly installs a fresh scope in
an existing network process and returns its recipient FD number to init. It holds
image gates in the sole init-to-network order and publishes only after successful
result copyout. Init then notifies the authenticated network control endpoint.
A fresh scope establishes a new attachment, not continuation or replay of the old
queue. Active sibling interfaces retain their identities and work independently.

### Validation

`test-network-nic-queue` runs the private ledger/ring/parser under ASan/UBSan;
`test-network-nic-queue-tsan` adds concurrent host race coverage. The same ring
fixture runs in `test-userspace`. `test-network-nic-transport` runs the production
owner/control loop with simulated hardware completions under ASan/UBSan, including
TX errors, cancellation, deferred drain hints and malformed-cursor retirement.

`make -j32 test-nic-multi` and `test-nic-multi-uefi` run normal boot-owned protection
with two e1000e devices on separate ACS groups/domains. Select `IOMMU_TEST_VENDOR=
intel` or `amd`; `NIC_TEST_MULTI_UNIT=1` places the NICs on separate emulated engines.
Run VMs sequentially. Each run verifies 160 shared data frames, 20 starvation
frames and 80 copied regression frames on isolated host socket peers. No host NIC,
TAP or external network is used. The runner requires signed-role evidence, exact
packet contents, live isolation, peak four hardware TX slots and lifecycle markers;
it retains command JSON, ACS readback, serial and frame records under BUILD_DIR.

Coverage includes one/two-interface launch, failed-copyout rollback beyond the
object budget, wrong-driver queue rejection, readonly cursor ceilings, full CQ,
RX starvation, cancellation after hardware commitment, delayed CQ consumption
during DRAIN, and joined registration/mapping retirement. It kills one driver
with posted RX while the other carries shared traffic, verifies retained backing
without invented completion, and attaches a replacement through fresh delegation.
Copied-path checks additionally restart the second card while the first is free.
These are functional KVM results, not physical NIC or throughput qualification.

## Modern virtio queues

The reviewed Q35 provider admits the exact modern PCI capability/BAR layout,
VERSION_1, ACCESS_PLATFORM and MAC. MQ also requires CTRL_VQ. Configuration,
queue addresses, the control queue and MSI-X programming stay kernel-owned;
only notify pages and the private data arena are CPU-mapped to `nic-drv`.
The control page remains within that driver's DMA domain: its acknowledgements
never prove retirement. Reset plus the existing IOMMU/IRQ retirement protocol
must finish before backing reuse; unknown completion retains the full grant.

The default `NIC_QUEUE_PAIRS=0` selects the smaller of the online CPU count and
the device's advertised maximum, following [Linux's virtio-net probe](https://github.com/torvalds/linux/blob/v6.12/drivers/net/virtio_net.c).
A positive value supplies an explicit test or deployment preference. The device
grant allocates, charges and maps DMA backing for the selected pairs plus the
kernel control page. The IOMMU and userspace see contiguous ranges over
independently allocated physical frames. CPU revocation and completed DMA
retirement precede frame reclamation. The control frame has no userspace alias. MQ requires the control queue's notify slot (twice the
advertised maximum) to fit inside the reviewed 4 KiB aperture with a four-byte
stride. This layout supports up to 511 pairs. If the control slot lies outside
the aperture, the provider uses a single pair without MQ. A single remapped MSI-X route
wakes the dispatcher, which publishes advisory events to scheduler-managed
pair workers. Discovery negotiates features with bus mastering disabled, then
reads the device's reset queue sizes. Each direction uses the smallest
advertised maximum across selected pairs so every pair shares a DMA stride.
Split rings and private 2 KiB packet buffers are sized from those depths.
The driver allocates descriptor leases and a TX free-slot stack at setup.
The shared network/driver SQ and CQ have their own negotiated depth.
[Virtio split-ring and queue-size rules](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html#x1-410007) and
[Linux modern PCI queue setup](https://github.com/torvalds/linux/blob/v6.12/drivers/virtio/virtio_pci_modern.c).
No checksum/GSO/RSS offload is negotiated. RX snapshots precede descriptor repost;
short valid frames are zero-padded to the common 60-byte Ethernet contract.

The initial copied `queue_open` selects one immutable pair and returns actual
pair count/index. Each pair accepts one delegated network client. A process-bound
NIC delegation is still required; queue numbers are not authority. Workers join
before transport destruction or whole-controller revoke. Failure on any uncertain
pair retires the entire instance, not an independently assigned queue.

`make test-nic-mq NETWORK_OWNERS=4` (also `test-nic-mq-uefi`) uses mixed e1000e/
virtio devices by default; `NIC_MQ_MODEL=virtio` selects two modern devices.
The explicit fresh `unshare -Urn` fixture supplies real multiqueue TAP descriptors
without touching host interfaces or routes. Scripted traffic deliberately selects
RX queues and tests every negotiated pair. The AMD-Vi UEFI fixture exercised
32 virtio pairs with eight guest CPUs and 256 RX/TX descriptors per pair. It
checked per-pair traffic and DMA sizing and restarted the signed provider after
retirement. The VT-d UEFI fixture selected two of four advertised pairs
automatically and checked 512 RX and 256 TX descriptors per pair. The separate
[network benchmark](network-benchmark.md) uses natural flow placement.

## Scoped diagnostics

The driver allocates one pending control record per accepted peer and sizes
its readiness snapshot from those records. Linux-style `net.core.somaxconn`
limits the kernel listener backlog. Accepted peers remain subject to descriptor
admission and a five-second first-message deadline. Queue workers and their
private notification backing follow the negotiated pair count.

`nic-info --stats` performs a one-shot optional raw-protocol query without taking
an active data worker. Counters are advisory worker publications, not an atomic
whole-driver snapshot. Realtek reports physical carrier/speed/duplex; other
backends report unknown carrier until they implement that observation.
`nic-info --moderation [RAW16]` is a root-only Realtek diagnostic control; delegated
network clients cannot change it. See [Realtek runtime controls](rtl8169.md) for
encoding, unknown outcomes and native qualification status.
