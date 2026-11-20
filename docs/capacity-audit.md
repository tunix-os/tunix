# Capacity audit

The November 2026 review follows the TCP ingress path from device descriptors
through application delivery, and samples the VM, VFS and device registries it
depends on. The rows below name admission or performance limits visible in the
source. They are not evidence that every limit costs time on a desktop workload.

| Area and source | What happens at the limit | Follow-up and acceptance test |
| --- | --- | --- |
| Socket broker and directories in `kernel/ipc/network_socket.cpp` and `{tcp,udp}/server.hpp` | Protocol socket objects now allocate per endpoint. The broker still has 2,048 retained endpoint slots, including 512 per real UID, and directories and listener state have separate admission limits. | Replace fixed broker and directory ceilings with charged growth. Include listener tickets, close/retirement and a many-connection live test. |
| `owner_matrix.hpp`, `socket_ids.hpp` and `runtime/service.hpp` | Up to 16 power-of-two logical owners, up to two delegated interfaces; the lane matrix allocates for every ordered pair. UDP, output, error and frame lanes still have 32 entries. The packet allocator has 128 slots per worker. | Add inactive-pair discovery and lazy lanes before increasing owner count. For each message type distinguish retry-safe backpressure, deliberate lossy hints and datagram loss. Exercise a stalled peer alongside a healthy one. |
| NIC transport in `include/tunix/nic_queue.h` and `network/nic_contract.hpp` | Software credits grow within negotiated ring geometry. The 4,096-entry upper bound is shared ABI admission policy; the Realtek DMA descriptor count is a different resource. | Keep byte and pinned-memory accounting explicit if extending the ABI. Qualify stalled peers and ring replacement without reusing live DMA backing. |
| IPv4 `internet/owner.hpp` | 256 inline output frames, 16 pending records and 16 cached paths per instance. Output pressure and cache eviction have different costs. | Measure output refusal, unresolved-neighbor pressure and cache churn independently under many-peer traffic. Fund queued payload by bytes and neighbors by identity. |
| IPv6 neighbors in `ipv6/neighbor.hpp`, DNS decoding in `resolver/{wire,answer}.hpp` | Each IPv6 owner uses 64 neighbor entries. The DNS decoder refuses over 256 records and the answer model holds 32 addresses. These are implementation choices within the larger wire limits. | Budget unresolved neighbors separately from reclaimable cache entries; test many concurrent neighbors. Move DNS record scratch off the stack and cap work and decoded bytes per request. Exercise a large valid TCP DNS response and malformed compressed names. |
| TCP memory in `tcp/receive_pool.hpp` and service tuning | Chunks grow on demand but stop at a configured service budget, 64 MiB by default. The tuning interface itself tops out at 1 GiB. The per-connection sequence-space and negotiated TCP window impose independent ceilings. | Expose distinct accounting and pressure for sockets and handoff. Derive default aggregate funding from available memory and test fairness with many readers before lifting the configuration ceiling. |
| VM in `kernel/mm/user_memory.cpp`, `kernel/include/kernel/cache_mappings.hpp` and `cpu.hpp` | 65,536 reverse mappings per resizable shared-memory object and 32 CPUs for active-space masks and TLB acknowledgments. Additional RAM alone cannot extend either. | Bound shared-memory resize scratch and time under the membership lock before removing its cap. Replace fixed CPU masks end to end. Exercise mapping revocation and shootdowns above the old thresholds. |
| VFS in `vfs.hpp`, `vfs.cpp`, `mount_namespace.hpp` and `mount_events.cpp` | Descriptor pages grow until `TU_OPEN_MAX` (1,024). Close/duplication paths have scratch sized for that ceiling. Mount admission stops at 32 namespaces and 2,048 retained views. | Use per-process FD limits with paged iteration and bounded scratch. Charge namespace and propagation objects on demand. Include detached FDs and concurrent clone/propagation in stress tests. |
| Storage in `block_device.hpp`, `block_observation.hpp`, `nvme_protocol.hpp` and NVMe startup | 16 block devices; two NVMe controllers and four I/O queues per controller. NVMe allocates namespace state for admitted IDs. Observation and storage-control arrays also assume the disk ceiling. | Enumerate namespaces across Identify pages and size registry entries on discovery. Negotiate queue count/depth with controller, CPU and DMA/MSI-X resources. Exercise sparse IDs, multiple controllers and hot retirement before reusing identities. |
| PCI discovery in `kernel/include/kernel/pci.hpp` and `kernel/pci/discovery.cpp` | Discovery rejects more than 32 firmware roots before enumeration. This is independent of the bus-number field within each segment. | Allocate root records from the validated firmware count and preserve scoped configuration/IOMMU ownership. Test multi-segment identity at the old boundary. |
| USB in `kernel/drivers/usb/xhci/internal.hpp` and `controller.cpp` | Two controllers, eight slots and four HID interfaces are software provisioning choices. The trusted inventory and DMA backing depend on them. | Provision from controller capabilities and device enumeration under a DMA budget. Test a hub tree with more than eight devices plus disconnect during transfer. |

**Limits to keep distinct.** The default file-page residency follows the global
cache budget (`kernel/fs/file_pages.cpp`); the 128-entry constant in
`kernel/include/kernel/file_cache.hpp` is bootstrap storage; `vm.file_cache_pages=0` selects automatic
admission. The length of a page-I/O batch or NIC scan bounds time per turn and
can stay small while resident bytes or queued work grow. The NIC wire-ring
geometry is immutable after negotiation because both peers map it. Increasing
live capacity across that boundary requires a negotiated replacement. None of
these is a reason to impose the same number on a private software backlog.


## Linux reference policies

- Linux allocates a protocol object on socket creation and attaches it to a
  file descriptor. Tunix now allocates protocol objects on admission. The
  kernel broker still charges retained descriptions through provider release.
  [Linux protocol allocation](https://raw.githubusercontent.com/torvalds/linux/master/net/core/sock.c)
  [Linux socket descriptor publication](https://raw.githubusercontent.com/torvalds/linux/master/net/socket.c)

- Linux grows its descriptor array and allocation bitmaps with demand. The
  process's `RLIMIT_NOFILE` governs admission under the tunable `fs.nr_open`
  ceiling, which defaults to 1,048,576. Apply that model after replacing
  hard-limit-sized scratch and the fixed FD-name table. [Linux descriptor
  implementation](https://github.com/torvalds/linux/blob/master/fs/file.c)
  [Linux fs controls](https://docs.kernel.org/admin-guide/sysctl/fs.html#nr-open)
- Linux's `vm.max_map_count` limits areas per process. File and image reverse maps
  in Tunix now account allocated membership without an independent per-object
  cap. The shared-memory resize path still has a separate cap because it
  snapshots memberships under IRQ exclusion. [Linux VM controls](https://docs.kernel.org/admin-guide/sysctl/vm.html#max-map-count)
- Linux enumerates NVMe active namespace pages by resuming after the last ID
  and sizes PCI queues from host and controller resources. Tunix now decodes a
  whole Identify page and sizes namespace storage to the admitted IDs. Extend
  enumeration across pages when the block registry can publish those IDs.
  [Linux namespace scan](https://raw.githubusercontent.com/torvalds/linux/master/drivers/nvme/host/core.c)
  [Linux PCI queue setup](https://raw.githubusercontent.com/torvalds/linux/master/drivers/nvme/host/pci.c)
