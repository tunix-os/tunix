# First userspace NIC driver

The first real-device interface is an Intel 82574L (`e1000e`) raw Ethernet service.
It is implemented inside tunix: the ring-3 driver programs descriptor rings and
queue doorbells, consumes completion descriptors, and waits on kernel IRQ
notifications. There is no ARP, IP, routing, socket network stack, DHCP, DNS, or
network policy service. The host test is only an isolated Ethernet peer.

## Ownership and authority

The signed `/bin/nic-drv` image has compiled role `TU_ROLE_NIC`, UID/GID 2,
endpoint `ethernet`, and the same controlled launch/directory replacement protocol
as EDU. Only init's active role can launch it. Ordinary exec does not grant the
role. The controlled launch inherits no ambient descriptors or environment; the
driver enters capability mode before publishing readiness. Its private endpoint
accepts UID-0 clients that possess the connection directory and checks the service
incarnation and increasing request sequence on every request.

The profile reserves one 32-KiB DMA arena, one DMA object and one IRQ route per
instance. Two role slots allow an old retired-but-held instance and its replacement;
there is only one NIC binding in the initial fixture. Quarantine keeps both the
resource charge and binding unavailable. The legacy experimental EDU manager does
not enumerate or grant NIC bindings.

The reviewed provider matches `8086:10d3`, class `020000`, revision 0. All four
assigned BAR extents are reserved before quiescence or probing. Generic firmware
root/bridge ownership, complete acquisition tokens, isolation groups, live ACS
checks and whole-unit IOMMU handoff still gate activation. The provider checks MSI-X
is disabled and uses one remapped MSI notification. It does not infer authority
from a PCI ID alone.

Userspace receives BAR0 offsets `0x2000..0x3fff`, containing RX/TX queue registers.
The kernel retains control/reset, NVM/flash, PHY/MDIO, MAC filters, PCI configuration,
MSI/MSI-X routing and other BARs. Queue registers allow arbitrary descriptor
addresses, but the IOMMU exposes only the grant's arena at IOVA `0x1000..0x8fff`.
The arena has eight RX descriptors, eight TX descriptors, eight independent
2048-byte RX buffers and four independent 2048-byte TX buffers. The nonblocking
`E1000Queue` engine permits four outstanding TX requests and reclaims each buffer
only after descriptor completion. The copied endpoint still submits one at a time. Memory
publication/consumption uses release/acquire fences; MMIO uses UC mappings.

The shared grant runtime now has a small trusted provider interface for interrupt
mask/ack/arm, posted-write readback, drain, sanitization and queue start. Device
providers do not replace lifecycle, group, authority or retirement checks. The
NIC drain disables queues and waits for the GIO master-disable acknowledgment;
reset and initialization happen in kernel thread context. IRQ hooks remain
nonblocking and GPR-only. CPU mapping retirement precedes drain and backing release
still requires completed DMA/interrupt invalidation and safe reuse. Failed proof
retains the grant and backing.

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
kernel retirement owns cleanup. There is no shared packet pool, scatter/gather,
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

## N2 transport foundations

The private NIC ledger, shared-ring view and control decoder are implemented under
`userspace/services/network/`; see [network runtime](network-runtime.md). They are
not connected to the live endpoint yet. Controlled multi-NIC admission, scoped
network-role delegation, protected mapping enrollment and shared-queue traffic
remain N2 work. The existing copied endpoint and its authority policy remain in use.

`test-e1000-queue` exercises the production descriptor engine with four simultaneous
TX slots, independent payloads, full-queue refusal, wrap, terminal errors and RX
validation under ASan/UBSan. The live BIOS/UEFI NIC fixtures exercise the extracted
engine through the existing sequential endpoint; they do not yet qualify concurrent
hardware TX or the new shared transport.
