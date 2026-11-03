# NVMe block support implementation plan

Working note, 2026-11-03. Kept outside Doxygen's input directories. Implementation is complete; the
stages below preserve the agreed scope. Current interfaces and limits are in
[the NVMe guide](../docs/nvme.md) and [storage guide](../docs/storage.md).

## Direction and starting point

Keep NVMe and the generic block layer in kernelspace. Reuse the existing media
ownership, cache, partition, FAT32/ext2 and power-control contracts. Do not create
a parallel disk registry or filesystem-specific NVMe path.

At the start, `block::Device` already offered transport-independent
submit/cancel/wait/release, but its queue allowed only one active command and
root selection assumed registry device zero. The implementation retained AHCI
FIFO policy, added concurrent NVMe ordering and explicit root selection, and
reused the pre-existing NVMe handoff inspection/shutdown helpers.

Use Linux blk-mq as a reference for internal queue organization, and io_uring
for submission/completion separation, batching and resource lifetime. A Linux
io_uring-compatible ABI is not part of this task.

## Stages

### 1. Generic disk and asynchronous request contracts

- Retain `block::Device`, checked geometry, media gates and generation-tagged
  tickets. Separate reusable request lifetime from AHCI's single-command FIFO.
- Add transport-neutral metadata: transport, PCI address, model/serial and
  namespace identity where applicable. Distinguish boot-local registry identity
  from persistent media identity. Extend native observation compatibly for lsblk.
- Add bounded nonblocking completion collection and completion-activity waiting.
  Preserve a synchronous wrapper for existing clients; no waiting thread per I/O.
- Specify partial batch admission so every accepted request is unambiguous.
  Reserve request, buffer and completion capacity before accepting work. Slow
  consumers apply backpressure; completions must never be dropped.
- Preserve write snapshots, successful-read copyout, explicit release, queued-only
  cancellation and ownership retained by uncertain requests. Reserve writeback
  capacity independently of ordinary request exhaustion.
- Define queue-local locking, admission/publication points and wake ordering;
  avoid a global submission/completion lock and arbitrary callbacks in hard IRQ.

### 2. NVMe protocol and namespace discovery

- Organize code under `kernel/drivers/storage/nvme/`, separating protocol helpers,
  controller lifecycle, queue handling, namespaces and block adaptation.
- Implement checked registers, Identify Controller/Namespace, active namespace
  enumeration, queue negotiation and transfer-limit calculation.
- Initially support conventional NVM namespaces with 512/4096-byte logical blocks
  and no metadata/protection-information requirement. Validate supported versions,
  page sizes, capacities, doorbell ranges and transfer arithmetic; refuse
  unsupported formats explicitly. Do not assume namespace ID 1 or contiguous IDs.
- Support bounded multiple controllers/namespaces. Choose explicit resource limits
  during implementation against existing registry and DMA budgets; document them.
- Add host tests for wire structures, malformed identification, bounds and PRPs.

### 3. PCIe ownership, DMA and startup

- Add a reviewed Q35 provider using PCI resource/configuration ownership,
  complete-group admission, default-deny DMA and remapped interrupts.
- Enroll DMA domains before interrupt-remapping initialization, preserving AMD-Vi
  ordering. Kernel ownership does not bypass isolation or firmware handoff checks.
- Reuse checked handoff helpers. Allocate owned admin queues/DMA storage, perform
  bounded controller transitions and discover namespaces. Bounded polling is
  acceptable during startup before interrupts are established.
- Consolidate fault-owner dispatch behind a small common interface where useful,
  rather than spreading new NVMe special cases through IOMMU code. Preserve one
  fault consumer per unit and attribution before publishing successful I/O.

### 4. Concurrent runtime I/O

- Implement Read, Write and Flush, checked PRPs, command-ID ownership, completion
  phase/wrap handling, out-of-order completion and queue-local synchronization.
- Start with owned staging/DMA buffers. Establish correctness with one I/O queue
  pair, then add bounded CPU-affine queue pairs negotiated against hardware and
  interrupt resources. Keep AHCI working through the same block interface.
- Prefer MSI-X and interrupt-driven runtime completion. Keep hard IRQ bounded;
  defer copying, allocation and substantial completion processing to workers.
- Batch doorbell publication and completion draining when work is available,
  without delaying isolated requests merely to build a batch.
- Implement a per-namespace barrier across queues: preceding writes complete,
  Flush executes, and subsequent mutations cannot cross the barrier. Submission
  ring order alone does not imply execution order or durability.
- Keep software ticket generations distinct from bounded hardware command IDs;
  reuse requires proven retirement, not a timeout or cancellation request.

### 5. Containment and power lifecycle

- Distinguish definitive command failure from uncertain execution. Validate
  completions before recycling IDs or buffers; do not automatically replay writes.
- Controller failure, malformed completions and attributed DMA faults close
  admission. Retain DMA/staging and ownership when retirement is uncertain;
  clearing bus mastering alone is not a drain proof.
- Cover controller-wide failure across namespaces, unit overflow containment and
  unrelated-owner progress. Preserve the existing unknown-requester policy.
- Integrate controller shutdown after filesystem freeze/flush and before ACPI
  reset/S5. Failures after clean-state commit retain frozen storage and stop.

### 6. Filesystems, root selection and launch targets

- Exercise partition/cache/FAT32/ext2 through the common block API, without
  transport-specific filesystem branches.
- Select roots explicitly: persistent partition identity where available, or an
  explicit controller/namespace/partition selector for fixtures. Reject ambiguity;
  enumeration order must not select a different disk. Media identity is not itself
  authority to activate a controller or write a partition.
- Add a selector such as `ROOT_TRANSPORT=ahci|nvme` to VM/image targets and demo;
  initially retain AHCI as default. Use disposable images and mixed-device tests.
- Keep raw userspace disk descriptors outside this task. Observation grants no I/O
  authority; registry names do not automatically become /dev nodes.

### 7. Validation, documentation and physical qualification

- Host tests: parsing, arithmetic, PRPs, queue wrapping, invalid/stale completions,
  partial admission, cancellation, pressure, retained resources and flush barriers.
- Sequential BIOS/UEFI QEMU runs with AMD-Vi and VT-d: multiple controllers and
  namespaces, concurrent producers, 512/4096-byte sectors, reserved writeback,
  timeouts, faults, late completions, persistence and reboot/shutdown. Include
  production images, AHCI regressions and affected service-execution profiles.
- Preserve commands, images/source identities and relevant test evidence under
  BUILD_DIR. Performance runs require verified affinity, backend qualification and
  no concurrent builds/stress; functional VM coverage is not performance evidence.
- Qualify N100 separately: reviewed whole-group handoff, Identify and read-only
  partition/filesystem access first. Existing shutdown evidence does not qualify
  native I/O. Physical writes require an explicitly selected test destination;
  no host partition provisioning or destructive operations are implied.
- Document completed interfaces/limits in storage and API documentation. Update
  the older diagnostic logging plan to consume this driver rather than duplicate
  its implementation stages. Disk logging remains a separate feature.

## Deferred work and extension boundaries

Defer a userspace async ring ABI, permanent submission polling threads, general
linked-operation graphs, hotplug, automatic reset/recovery, multipath, discard,
advanced power management and zero-copy DMA. Bounded multi-queue support and
multiple namespaces are included in this task.

Leave room for registered buffers, but do not weaken current snapshots. A future
registered-buffer mode needs explicit borrowing semantics, backing pins, rights,
quotas and coordinated retirement with unmap/resize. DMA cannot outlive backing.
Shared-memory resize must not silently invalidate an accepted transfer.

A future native async API could share completion semantics across kernel files
and userspace services while retaining different transports. File access must
never imply direct NVMe queue or DMA authority. Existing synchronous/POSIX-style
interfaces remain supported; compatibility wrappers can be layered later.

## References

- Existing contracts: `docs/storage.md`, `docs/device-protection.md`,
  `docs/device-contract.md`, `docs/power.md`, `docs/shared-memory.md`.
- Existing physical work: `docs/n100-hardware.md`,
  `docs/n100-handoff-work.md`, `docs/diagnostic-uefi-plan.md`.
- Local QEMU behavior: `qemu/docs/system/devices/nvme.rst`.
- [NVMe specifications](https://nvmexpress.org/specifications/): Base, NVM Command
  Set and PCIe Transport; pin applicable revisions during protocol implementation.
- [Linux blk-mq](https://docs.kernel.org/block/blk-mq.html).
- [liburing interface documentation](https://github.com/axboe/liburing/blob/master/man/io_uring.7).

## Completion (2026-11-03)

Foundation committed as `42a7781`; all seven stages are implemented. Completed
contracts, limits and extension boundaries live in docs/nvme.md and docs/storage.md.

Validation passed:

- Full host suite, production parser/queue tests and GPR-only instruction audit.
- 48 raw NVMe profiles across BIOS/UEFI and AMD/Intel: normal I/O, single-queue,
  two-controller/four-CPU, queue pressure, faults, refusal and unit overflow.
- 40 AHCI regression profiles and eight NVMe FAT32/ext2 profiles with NIC coexistence.
- NVMe root reboot/shutdown plus mixed AHCI/NVMe root selection under BIOS/UEFI,
  including unchanged unused disks and external filesystem consistency checks.
- Service execution with required native MWAITX, AUTO and masked fallback.
- `make demo ROOT_TRANSPORT=nvme`: fresh populated ext2 root, BusyBox prompt
  and `lsblk` reporting the mounted namespace. Doxygen completed without warnings.
- Read-only FAT32/ext2 diagnostic code under OVMF, followed by physical N100 GPT
  and FAT32 reads, remapped interrupts, USB shell and normal NVMe/ACPI reboot.

Evidence is under build/nvme/{final,overflow,read-probe}, build/nvme-{fat32,ext2},
build/power-results and build/linkr/nvme-verified.txt. The hardware report records
the root-port forwarding fix and native read-only boundary. Screenshots and
obsolete transfer staging were deleted after visual verification/transcription.
The existing physical ext2 filesystem uses unsupported resize_inode/dir_index;
its format was left unchanged. Physical writes remain explicitly unqualified.

Explicit controller/unit/partition selection implements the fixture alternative
in stage 6. Persistent GUID-based root discovery remains a separate extension;
boot-local metadata is not presented as persistent authority. Initial DMA depth
is capped by the existing 2-MiB engine mapping window, documented in docs/nvme.md.
No changes to that protection boundary are implied.
