# Hardware observation, logs and compatibility delivery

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

Status: checkpoint 1 in progress. Initial CPU/PCI typed queries and lscpu/lspci
text/JSON commands are implemented; see hardware-observation.md for exact limits.
Full CPU model/features/qualification, PCI capabilities/provider binding and
selectable columns still remain in checkpoint 1. Remaining checkpoints pending. Each checkpoint
needs host tests, relevant sequential KVM tests and documented limits. Physical
N100 testing follows emulator qualification. Demo recovery fixes are tracked in a separate commit. No new commit authorization
is inferred solely from completion of a checkpoint.
