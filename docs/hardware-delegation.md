# Hardware delegation and service portability

Accepted architectural direction, 2026-10-30. This note records the policy agreed
during USB planning; it does not implement a new grant ABI or qualify additional
hardware. Existing admission, ownership and retirement contracts remain in
[device protection](device-protection.md) and [service identity](service-identity.md).

## Decision

Support direct hardware delegation where qualified, and treat mediated hardware
access as a first-class backend. Preserve application-facing service protocols
across both arrangements. Services can retain userspace protocol processing,
capability-scoped connections and shared-memory IPC even when the hardware
controller must remain kernel-owned.

IOMMU availability alone does not establish independent assignment of every
device. Reduced isolation granularity is a practical compatibility constraint
that the architecture must accommodate. We have no measured prevalence estimate;
this is not a claim that most modern systems lack useful isolation.

## Hardware boundaries

Device and interconnect behavior can make several PCI functions inseparable:
peer-to-peer traffic may bypass the IOMMU, functions may have internal paths
between them, or a bridge may obscure individual requester identities. An
isolation group represents the resulting ownership boundary. Motherboard layout,
chipset, bridges, devices and firmware matter; a CPU model or generation cannot
establish assignment eligibility. These are the constraints behind
[Linux VFIO's group model](https://kernel.org/doc/html/latest/driver-api/vfio.html).

DMA isolation, interrupt isolation, firmware handoff and safe reset/reuse are
separate qualification requirements. A device may operate within a protected DMA
domain yet lack an independent recovery mechanism: a bus reset can affect other
devices. Linux's [VFIO reset implementation](https://kernel.googlesource.com/pub/scm/linux/kernel/git/soc/soc/+/67f62eadfb575b06e71159b7919025d3356153fa/drivers/vfio/pci/vfio_pci_core.c)
explicitly accounts for that shared reset scope. Successful activation alone
does not prove safe restart after driver failure.

## Backend selection

| Qualified hardware situation | Ownership and service arrangement |
| --- | --- |
| Independently isolatable device with a supported containment/lifetime protocol | Direct userspace driver grant, subject to existing kernel policy |
| Inseparable group whose members can all share ownership | One trusted driver domain owns the complete group and exposes narrower service interfaces |
| Group includes devices that must remain kernel-owned, or independent delegation is unqualified | Kernel-owned hardware backend with scoped operations for userspace protocol/class services |

Separate processes within a common hardware trust domain may retain CPU memory
protection. Do not describe them as independently DMA-isolated when their hardware
authority cannot enforce that boundary. Group ownership must cover every member
and its firmware/reset obligations; it is not a way to bypass admission.

Unknown isolation must refuse direct grants. Do not fabricate finer groups or
silently permit unsafe DMA to preserve a desired driver placement. Mediation also
requires a qualified backend: it validates operations and owns hardware access,
but does not magically resolve unknown firmware ownership or unsafe teardown.

The service protocol should retain the same authority, request/completion,
cancellation, backpressure and peer-loss semantics across backends. Capabilities
may advertise supported operations and limits. Backends need not have identical
performance or support transparent live switching. Preserve generations and
explicit reconnection; never replay operations whose completion is uncertain.

## USB implications

The proposed initial USB arrangement is kernel-owned xHCI/USB transport with a
signed userspace HID/input service. The service receives scoped interface and
endpoint operations, rather than controller MMIO, arbitrary DMA addresses or
controller-wide reset authority. Keyboard interpretation and input distribution
can communicate directly with the terminal service over authorized userspace
IPC; terminal line processing and kernel foreground/session authority retain
their existing boundaries. Raw keyboard subscriptions require explicit authority.

USB bus polling does not require CPU busy polling. The controller schedules
periodic interrupt-IN transfers; completion interrupts can wake software. A
userspace implementation does not inherently require polling either. See the
[USB HID specification](https://www.usb.org/sites/default/files/hid1_11.pdf) and
[xHCI specification](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/extensible-host-controler-interface-usb-xhci.pdf).

Tunix's current N100 analysis yields one conservative PCI group, while the Linux
survey reports finer groups. This is not proof that the N100 cannot support an
independent userspace xHCI driver. Further platform evidence could qualify a
finer boundary. The successful native VT-d boot proves the controlled retained
platform handoff described in [the hardware report](n100-hardware.md), not general
physical device assignment. No result on either development host substitutes for
qualification of another board.
