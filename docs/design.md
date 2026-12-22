# Kernel design

## Project priorities

Tunix targets interactive desktop workloads on modern x86-64 hardware. Its
hybrid design explores how closely isolated userspace services can approach
in-kernel performance when the kernel authorizes setup and peers exchange
data through shared memory. IOMMUs isolate device DMA. Qualified WAITPKG or
MWAITX instructions let cooperating threads wait briefly before parking.
UINTR and FRED remain research directions.

Hardware-independent code consumes discovered capabilities, resources and
ownership records. Device protocols belong in the drivers that implement
them. A firmware fixup needs an observed deviation and a narrowly matched
owner. Carry this distinction through the SDK, services and applications.
The [display audit](display-portability-audit.md) gives a worked example.

Three priorities guide implementation decisions:

- **Scale with demand.** Size device tables from discovery and grow queues
  against accountable memory budgets. Hardware geometry, ABI constraints and
  resource policy can justify a ceiling. Document what happens at exhaustion.
  Bound the work done per turn independently so a large queue remains fair.
- **Measure the common path.** Desktop responsiveness matters alongside bulk
  throughput. Measure the cost of copies, kernel crossings, global locks and
  flushes under representative loads. Development guests normally start at
  8 GiB; smaller guests qualify pressure, compression and reclamation.
- **Keep guarantees explicit.** Permission checks, safe object lifetimes and
  truthful completion status are essential. Stronger persistence or isolation
  guarantees need a use case that justifies their cost. For storage, Linux is
  the reference for ordinary semantics and performance.

## Boot and protection

BIOS and UEFI GRUB load the same Multiboot2 kernel. Bootstrap validates CPU
features before entering optimized C++, establishes protected higher-half
mappings and prepares per-CPU entry state. A small fixed stub selects the
[kernel image placement](x86-execution.md#kernel-placement) before handing
off to the relocated kernel. The common Zen 3 / Tiger Lake
feature baseline includes CET shadow stacks. Ordinary kernel and IRQ code
uses general registers; handlers using SIMD explicitly preserve extended state.
KPTI gives userspace a restricted page-table root. PCID is optional, so the
entry path also supports processors that flush translations on root switches.
See [x86 execution and protection](x86-execution.md) for the assembly, paging,
shadow-stack and context-switch contracts.

Firmware tables describe interrupt controllers, PCI roots and IOMMU scopes.
The kernel discovers resources and checks device ownership before changing
routing or enabling DMA. A board-specific fixup requires evidence of a
protocol deviation and belongs in the subsystem that handles it. The initial
authenticated init comes from the embedded image. For disk boot, early init
can check the selected filesystem before activating it as the writable root.
See [hardware discovery](hardware-discovery.md), [device protection](device-protection.md)
and [filesystem mounts](mount-filesystems.md).

## Processes, scheduling and memory

CPU-local EEVDF schedules kernel workers and userspace tasks. Ordinary services
and drivers can migrate; a queue belongs to its logical worker across CPU
changes. Placement considers physical cores, SMT siblings and shared caches.
The scheduler and fast clock share responsibility for keeping thread time
monotonic across migration. See [scheduler policy](scheduler-model.md),
[interactive scheduling](scheduler-interactive.md) and [fast clocks](fast-clock.md).

A new [address space](process-address-space.md#executable-layout-and-aslr)
gets independent placement for images, heap, mappings and stacks. Dense
access can use 64 KiB batches and 2 MiB translations. Sparse faults start
small. The VM waits for TLB invalidations before reusing a frame. Under
pressure, it can reclaim [file cache](vm-cache.md) and
[compress individual pages](vm-pages.md) after splitting a large mapping.

Applications can launch [confined workers](confinement.md) with specific
files, libraries and service authority. A supervisor can combine these
restrictions with [application and job budgets](workload-resources.md).
Eligible [socket pairs](unix-direct.md) carry traffic through shared pages
even after exec. See [multiprocess measurements](platform-qualification.md)
for the costs of this design under load.

## Filesystems and storage

The VFS, page cache, filesystems and block drivers stay in the kernel. Keeping
pathname lookup, page faults and block submission together avoids a service
round trip on frequent operations. Ext2 buffers ordinary data and metadata
writes. Applications request persistence with explicit synchronization;
clean shutdown drains writable mounts. Unsynchronized ext2 changes can be
lost after a crash, and the filesystem may need checking. FAT32 synchronizes
structural edits. See [filesystem synchronization](filesystem-sync.md),
[ext2](ext2.md) and [storage measurements](storage-benchmark.md).

## Userspace services and device ownership

The kernel controls process identity, descriptor rights, mappings and device
grants. Userspace implements terminal line processing, network protocols and
selected device drivers. For a TCP receive, for example, the NIC driver owns
the authorized hardware queue, `network-srv` owns TCP state, and libc exposes
socket reads to the application. Shared queues carry steady-state traffic;
setup, revocation and retirement retain kernel enforcement. Backing stays
owned until accepted work and DMA have retired. See the [ownership map](architecture-overview.md),
[IPC contracts](ipc.md) and [service-backed libc dispatch](service-dispatch.md).

The kernel, init, libc and core services ship together. A userspace driver can
be packaged and updated independently against the published driver ABI. At
controlled launch the kernel checks the running ABI and authenticates the
exact executable before granting access to the selected device. A driver's
signature establishes its identity; its device grant determines what it can
operate. See [service identity](service-identity.md) and
[driver package admission](tpkg.md#userspace-driver-packages).
