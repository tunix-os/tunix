# N100 userspace Realtek NIC implementation plan

Approved 2026-11-08; R0 survey and source pinning are complete. R1 defines the approved full BAR2 authority
and shared DMA layout; see `docs/rtl8169.md`. R2 trusted-provider integration is implemented behind default-off N100_NIC;
R3 named userspace backend, bounded firmware interpreter and launch integration
are implemented. R4 network profile, explicit configuration staging and scoped diagnostics are
implemented. R5 native qualification is in progress. This is a working note,
excluded from Doxygen. Move completed contracts into subsystem documentation and
remove finished planning material as the work progresses.

## Objective and boundaries

Run the N100's Ethernet NIC as signed `/bin/rtl8169-drv`, using Tunix device
grants, IOMMU-restricted DMA, remapped interrupts and shared NIC queues connected
to `network-srv`. Protocol processing remains in the existing network service;
applications retain the native/libc socket interfaces and direct shared path.

The recorded board survey identifies PCI `01:00.0`, Realtek RTL8168H/8111H,
`10ec:8168`, revision 15. The N100 platform profile keeps it inactive unless the explicit NIC option is
selected. Refresh the exact MAC/PHY revision, resources and isolation evidence
before admission; a PCI ID or Linux's initialized state is insufficient.

Initial scope is this verified variant, Ethernet MTU 1500, hardware MAC address,
autonegotiation, link reporting and bounded RX/TX rings. Defer jumbo frames,
VLAN/checksum/segmentation offloads and power-management features. DHCP is separate
work; reuse existing static interface/address/route configuration.

Native qualification is in progress. The memory-decode fix passed hardware
retest, including a clean USB-shell reboot. Controlled launch then refused the
NIC; the boot catalog still has one whole-platform isolation group. A retained
NIC-root-port ACS enable/catalog finalization path passed native admission;
Firmware, gigabit carrier, LAN/Internet TCP transfers, ICMP, moderation controls
and persistent file hashes passed. Graceful/forced restart passed; a UDP fixture
receive timed out during the documented recovery quiet period. Linux recovered
the synchronized log and confirmed the lifecycle checks passed. The fixture
now preserves PID 1 and waits on published recovery status before UDP testing. UDP echoes and fragment reassembly now pass after honoring that gate. Physical cable down/up and a fresh 64-MiB transfer now pass. R5 is complete;
R6 final CPU/moderation comparisons and production demo deployment remain. Use disk-backed logging
and Linkr for native qualification; no serial channel is available.

## R0 — Inspect hardware and establish provenance

- Refresh Linux PCI configuration, BARs, IOMMU group, parent bridge/ACS state,
  interrupt capabilities, permanent MAC, negotiated link and firmware information.
- Compare that inventory with Tunix's actual firmware handoff state. Resolve
  requester aliases and complete group ownership before granting the device.
- Use a pinned Linux `r8169` revision as the main hardware reference for variant
  detection, reset, PHY initialization and descriptor processing. Cross-check
  FreeBSD `re` for queue handling, interrupt moderation and recovery.
- Determine whether this exact variant needs `rtl8168h-2.fw`, how initialization
  uses it, and its distribution terms before adding any firmware payload.
- Record upstream commit IDs, original paths, hashes, notices and native changes.
  Review each source's license before copying; do not assume all BSD files have
  identical terms. Adapt hardware logic to native interfaces without importing
  an entire Linux/FreeBSD kernel compatibility layer.

Starting references (pin commits before implementation):

- [Linux v6.18 r8169](https://raw.githubusercontent.com/torvalds/linux/v6.18/drivers/net/ethernet/realtek/r8169_main.c)
- [Linux v6.18 PHY configuration](https://raw.githubusercontent.com/torvalds/linux/v6.18/drivers/net/ethernet/realtek/r8169_phy_config.c)
- [FreeBSD releng/15.0 re](https://raw.githubusercontent.com/freebsd/freebsd-src/releng/15.0/sys/dev/re/if_re.c)

Deliverable: exact hardware inventory, variant/firmware requirements and source
provenance, with unsupported variants rejected explicitly.

## R1 — Resolve hardware authority and MMIO granularity

Reuse existing grant lifetime, catalog identity, whole-group ownership, retained
BAR reservations, DMA arena and remapped IRQ machinery. Read `docs/nic.md`,
`docs/device-protection.md`, `docs/platform-drivers.md` and the current provider
implementations before extending them.

The key open decision is register-page authority. Realtek's compact layout may
place queue doorbells, reset and interrupt controls on the same mapped page.
An offset-restricted software API does not restrict a directly mapped page.
Inventory every control reachable through the proposed mapping, including
indirect register windows and any device mechanisms affecting containment.

Determine whether whole-device control can safely be delegated under kernel
confinement and revocation. Otherwise identify the minimal mediated operations,
preferably a doorbell per batch rather than per packet. Present the actual
security/performance tradeoff before choosing a materially different boundary.
Do not silently weaken ownership checks or substitute a kernelspace packet driver
if physical delegation fails.

Deliverable: reviewed mapping/authority matrix, IRQ ownership and teardown order.

## R2 — Trusted provider and physical handoff

Suggested source boundaries, adjusted to existing interfaces during implementation:

- `kernel/device/rtl8169.cpp`: device-grant provider integration.
- `kernel/drivers/net/rtl8169/`: reusable reset, quiescence and required trusted helpers.
- `kernel/platform/azw_n100/`: board-specific acquisition and upstream bridge policy.

Implement bounded reset/drain deadlines, DMA admission before bus mastering,
interrupt routing and safe retirement after process loss. Retire userspace access
before reclaiming hardware ownership; retain backing when DMA retirement is
unknown. Bus-master disable alone does not prove all DMA has retired.

Extend platform admission to support USB keyboard, NVMe root and NIC together.
Preserve whole-unit handoff, graphics restrictions, group closure and existing
device lifetimes; do not bypass combined-profile restrictions without tracing
their underlying assumptions.

## R3 — Userspace backend and named-driver launch

Add the queue backend under `userspace/services/nic/rtl8169/`, building
`/bin/rtl8169-drv`. Share the existing NIC service framework, capability checks,
copied diagnostic protocol and shared RX/TX transport.

Extend signing, init selection and root/recovery inventories to associate each
approved driver image with its admitted hardware policy. Preserve the common
NIC role, per-device resource charging, multiple independent instances and exact
provider-incarnation binding. Ordinary exec must not confer driver authority.

Implement descriptor ownership, length validation, ring wraparound, DMA ordering,
padding/FCS behavior and definitive completion. Never replay uncertain TX or
recycle storage while device access remains possible.

## R4 — Efficient processing and network integration

Use preallocated packet storage, batched publication/completion and bounded
interrupt-driven polling. Drain available work before sleeping and recheck
readiness when arming interrupts. Use existing qualified WAITPKG wait helpers;
avoid permanent busy polling and per-packet setup/allocation.

Connect through existing NIC delegation and shared queues to `network-srv`.
Reuse `/etc/network/interfaces` and interface/address/route utilities. Choose an
explicit LAN address/gateway for native tests; do not copy QEMU NAT addresses.
Publish link changes, errors, ring pressure, drops and interrupt counts. Expose
useful supported moderation/budget controls through existing runtime tuning
mechanisms, with documented units and application boundaries.

## R5 — Functional and lifecycle qualification

- Host tests: descriptor ownership, wraparound, malformed completions, lengths,
  queue exhaustion, reset failures and link transitions.
- Sequential VM regressions: existing Intel/virtio NICs, shared transport,
  multiple instances, driver retirement/replacement and both IOMMU vendors.
- Required/AUTO/masked service execution after architecture/wait changes;
  native N100 WAITPKG evidence remains distinct from AMD MWAITX coverage.
- Native progression: link, raw Ethernet, ARP, ICMP, UDP, TCP, driver restart,
  cable disconnect/reconnect and concurrent USB/storage use.
- Verify stale capabilities never retarget a replacement and uncertain DMA keeps
  its resources pinned. Include allocation/admission failure paths.

Older emulated Realtek models do not qualify RTL8168H PHY/reset behavior. Keep
host/model evidence separate from native results. Record useful logs, verify
Linkr captures and delete images/obsolete transfer staging afterward.

## R6 — Demo and performance qualification

Transfer verified files against a controlled LAN peer first. Measure throughput,
CPU usage, drops, interrupt rate and queue pressure; distinguish network-only
transfers from filesystem-backed downloads. Compare Linux on the same NIC/link,
then exercise Tunix `httpget` over the Internet.

Completion: N100 boots the existing ext2 root, starts `rtl8169-drv` and
`network-srv`, retains USB keyboard/storage operation, applies network configuration
and transfers verified data through the ordinary userspace socket path. Document
supported variants, authority boundaries, firmware/provenance, tuning, limitations
and reproduction commands. Preserve Linux as the normal recovery/default boot.
