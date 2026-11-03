# Hardware observation, logs and compatibility delivery

Status: all selected checkpoints are implemented, including the loadable adapter,
quiescent dlclose, process mount namespaces and signed opt-in compatibility views.
See [observation-compatibility.md](observation-compatibility.md) for the supported
subset and commands. Checkpoint notes below are historical implementation evidence;
subsequent entries supersede their pending-work descriptions.


Approved sequence (2026-11-02): native inventory APIs/tools; per-CPU logging and
BusyBox less; runtime dynamic loading; optional compatibility libraries and
filesystem service. Proceed autonomously unless a severe problem or architectural
choice requires review. This file tracks incomplete work across sessions.

## Contracts

Native typed, versioned, bounded queries are authoritative. Observation grants no
MMIO, DMA, IRQ, raw disk or USB control authority. Enumerate published inventories;
never probe hardware or bypass a mounted medium's ownership during a query.
Expose stable identities, explicit completeness/validity, generations and bounded
continuation. Ordinary unconfined users may read basic inventory; confined code
requires explicit delegation in a later descriptor interface. Do not disclose
serial numbers, raw addresses or authority-bearing handles by default.

Commands: lscpu, lspci, lsblk, lsusb, human-readable and JSON output. CPU reports
must separate advertisement, enablement and runtime qualification. Block metadata
includes registered disks, admitted partition and mount associations; firmware
ownership does not imply disk enumeration. USB needs general device publication
independent of the privileged input interface. Friendly ID databases stay optional
and userspace-owned. Names do not imply /dev nodes. Existing root images are never
implicitly repopulated.

Logging: bounded per-CPU record rings and an early-boot buffer, allocation-free
writers that never wait for readers. Timestamp validity, CPU, local sequence,
severity, component, loss and truncation are explicit. Snapshot dmesg merges by
timestamp; follow uses bounded reordering and identifies late records. No claim
of causal/global ordering. Privileged read-only log descriptors support poll;
console mirroring is separate. Fatal/NMI paths never wait on interrupted writers.

Pager: port the existing BusyBox less in the maintained fork, first adding a real
terminal-size query. Test pipe input with /dev/tty keyboard control, byte/line
buffer bounds, long lines, safe escape rendering, suspend/resume and restoration.
Full upstream less is later work.

Dynamic loader precedes compatibility adapters, but not native inventory/logging.
Refactor startup object/dependency machinery; add concurrent module registry,
dynamic TLS for existing/future threads, dlopen/dlsym/dlerror/dlclose, eager symbol
resolution and explicit scope/lifetime rules. Validate recursive constructors,
rollback, fork, thread creation, finalizers and TLS destructors. Code reclamation
requires explicit policy and application quiescence. Preserve CET/W^X/secure exec
and confinement. Authenticated services cannot load arbitrary unsigned code with
existing role authority. Lazy binding, dlmopen, IFUNC and broad Linux ELF support
remain separately justified extensions.

Compatibility: ordinary source-port libraries translate selected BSD/Linux APIs;
POSIX libc functions remain native. Optional supervised service exposes selected
read-only /proc and /sys views through a bounded userspace-filesystem bridge.
No global VFS/descriptor locks across IPC. Fixed publication authority, quotas,
per-open snapshots, failure/retirement semantics, and credential filtering precede
publication. Old handles never silently reconnect to replacement services. Neither
libraries nor filesystem views imply Linux/BSD binary compatibility.

## Delivery checkpoints

1. Record contracts and implement CPU/PCI query foundations and native commands.
2. Publish block/USB metadata and implement lsblk/lsusb.
3. Per-CPU logging, native log access and dmesg.
4. Terminal prerequisites and BusyBox less.
5. Runtime dynamic loading and lifecycle validation.
6. Compatibility libraries and read-only filesystem service bridge.
7. Selected compatibility views and actual source-port validation.

Status (2026-11-02): checkpoints 1 and 2 are in progress. CPU/PCI base and
additive detail queries, registered block geometry and a general managed-USB2
inventory are implemented. lscpu/lspci/lsblk/lsusb provide text/JSON output.
Remaining inventory work: live PCI provider binding, selectable columns/filters,
read-only filesystem/mount associations, arbitrary mount paths, and USB interface summaries.
Shared read-only catalog publication and final-reader invalidation are implemented.
Writable views now publish partition/filesystem/mount associations with invalidation
before mutation/release and truthful detach-versus-retained-file lifetimes. CPU
features are a documented bounded summary, not every CPUID leaf. USB coverage is
managed USB2 transports, not a claim about unowned controllers or USB3 ports.
See hardware-observation.md for exact contracts. The inventory foundation is
committed as bc5b896. The following writable-storage observation slice passed
full host tests, process-query BIOS/UEFI tests, MBR/GPT I/O invalidation tests,
mounted ext2 root checks, and ext2/FAT32 busy-unmount/retained-file tests.
Evidence is under build/partition-observation-*.log.

Checkpoint 3 implements bounded per-CPU retention, privileged snapshot/follow
descriptors and native dmesg; see kernel-log.md. Checkpoint 4 implements the
service-backed terminal-size query and reviewed BusyBox less; see busybox-port.md.
Checkpoint 5 implements native runtime loading and reclamation after application
quiescence; see runtime-loader.md. Checkpoints 6–7 remain pending: compatibility
adapters and the filesystem service bridge. Preserve this order: inventory, logging/pager, dynamic loading, then compatibility adapters.
Each checkpoint needs host tests, relevant sequential KVM tests and documented
limits. Physical N100 testing follows emulator qualification. Demo recovery fixes
and the initial CPU/PCI slice were committed separately as 1ed009e and f1670e2.
The user subsequently authorized commits between completed stages and continued
autonomous implementation.

Current validation: CPU/PCI/block production BIOS/UEFI checks and managed USB
runtime checks on both emulated IOMMU vendors passed. USB runs include both
firmwares, hubs, real shell command execution and three unplug/replug cycles.
Explicit MWAITX/AUTO/masked-fallback service-execution checks passed on the 9950X.
Full `make -j32 test`, expanded production process-info BIOS/UEFI tests, and
mounted ext2 block-observation tests (AMD BIOS and Intel UEFI) passed. The root
fixture exercises two admitted disks and executes lsblk from the mounted filesystem.
USB keyboard and BusyBox shell regressions passed on both vendors and firmwares;
nonpersistent xHCI descriptor/report/retirement tests passed with hubs on AMD BIOS
and Intel UEFI. Evidence: build/hardware-{final-*,usb-*,service-execution,observation-host,block-*}.log.

## Next inventory integration

Extend filesystem/mount associations to shared read-only views without assuming
that a partition has only one mount incarnation. Arbitrary mount paths
must follow current namespace topology, not cached names that can survive rename.
No observer may probe media or hold descriptor locks across backend work.

Live PCI binding needs publication by actual acquisition/grant/retirement owners,
not a lookup of matching policy or firmware reservations. Keep mutable binding
observations separate from the immutable PCI discovery kinds and preserve stale
incarnation detection. Device authority and observation IDs remain distinct.

Shared-reader catalog validation passed under ASan/UBSan, MBR/GPT BIOS/UEFI I/O,
and ext2/FAT32 writable transition tests (build/block-readonly-*.log).

## Runtime-loader design gate

The user selected reclamation after application quiescence. Final close must
respect dependency and registered TLS-destructor pins; application callers must
stop using exported function pointers before releasing the final handle.

Implemented loader groundwork includes error-returning ELF staging and rollback, bounded
object identities/dependencies, and separation from fatal startup diagnostics.
Runtime TLS must preserve the immutable startup/initial-exec offsets while giving
existing and future libc threads per-module dynamic storage. Raw CLONE_VM callers
cannot be silently treated as full libc TCBs. Constructor/finalizer calls must run
outside registry locks; fork hooks must cover loader and TLS publication before
reclaiming vanished sibling runtime mappings. Runtime library loading must reject
active signed service roles and preserve secure-exec source rules. Existing static
BusyBox/tools must not accidentally gain a second libc runtime through a plugin.


Checkpoint 5 validation: full host tests, production process-info BIOS/UEFI,
SELF_TESTS userspace, disk-backed dynamic/static execution and privileged exec
BIOS/UEFI, and AUTO/required MWAITX/masked-fallback service execution passed on
the 9950X. Evidence: build/loader-{reviewed-host,reviewed-bios,reviewed-uefi,final-userspace,
disk-*,privileged-*,service-execution}.log. One intermediate OVMF boot stopped
before Tunix output; the final BIOS/UEFI reruns passed. Physical N100 loading remains untested.
The loader suite includes repeated late staging rejection and confined pathname
denial as well as lifecycle, TLS and actual code reclamation.

Checkpoint 6 first slice: optional libtunix-observe DSO/archive and separate port
headers provide GNU get_nprocs and a read-only BSD sysctlbyname CPU subset.
Production BIOS/UEFI loader tests exercise the adapter and confinement; host
sanitizer tests cover size/error translation. See observation-compatibility.md.
The userspace filesystem bridge, supervised provider and selected /proc/sys
views remain to implement; this slice is not a full source-port qualification.

Bridge groundwork: VFS now has fallible open_unlocked preparation before FD
publication and outside topology locks. The kernel namespace self-test acquires
the topology writer from that hook, yields, and checks credential forwarding,
257 interrupted preparation rollbacks, FD-slot reuse and retained-node cleanup.
The immutable-manifest/per-open-snapshot design is recorded in
observation-compatibility.md. No remote filesystem is published yet.

The servicefs trusted backend is now implemented, with bounded immutable manifests,
per-open snapshots, interruptible deadlines, late-reply rejection, explicit mount
retirement and retained-backing quotas. Kernel-thread-provider self-tests cover
live VFS/queue/lifetime behavior; userspace authority/transport and supervision
are still pending. The user chose per-process mount namespaces before connecting compatibility
publication and requested a plan/design review. See mount-namespaces-plan.md;
the user approved process-wide views, single-thread-only switching, shared/slave
propagation and scoped delegation. Implementation has begun; the APIs remain
unimplemented until the namespace stages are validated.

Backend validation passed in full host tests and BIOS/UEFI userspace self-tests,
including a real five-second expiry and late-reply rejection. Evidence:
build/servicefs-{host-final,final-namespace,uefi}.log. These use a kernel-thread
provider and do not qualify an authenticated userspace transport.

The accepted compatibility compromise keeps filesystem contexts independently
reference counted, while native namespace membership stays process-wide. Future
Linux per-thread views can reuse the topology layer; unsupported thread-local
operations must fail explicitly today. The context ownership refactor is implemented. An explicit attachment index and
scoped resolver/getcwd now have kernel coverage. Trusted namespace lifetime and
topology cloning are implemented with retained quotas and revision rollback;
normal process traversal now carries the imported boot namespace and attachment
policies. Shared/slave propagation and descriptor-backed process namespace
cloning/entry are now validated. Scoped mount delegation and provider publication remain pending. Process walks
now release global admission before backend I/O and retain ordered namespace/
backing ancestry leases.

Final compatibility integration: signed role 6 formats selected public native
observations behind bounded per-open servicefs snapshots. `COMPAT_FS=1` starts
and delegates the provider; `compat-run` opts a command into private `/proc` and
`/sys` views. BusyBox sysctl exercises a real upstream source port. Namespace,
provider and snapshot lifetime tests cover isolation, ext2 backing sharing,
crash/restart, stale paths and bounded retention. Full Linux/BSD emulation remains
outside this selected adapter subset.
