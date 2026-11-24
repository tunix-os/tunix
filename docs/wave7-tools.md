# Pager, line editor and disk utilities {#wave7_tools}

The native ports include less 710 (`less`, `lesskey`, `lessecho`), GNU ed 1.22.5,
and a selected util-linux 2.42.4 profile: libuuid, libsmartcols, libblkid, libfdisk,
`uuidgen`, `blkid`, `fdisk`, `sfdisk` and `cfdisk`. Recipes pin release archives
and hashes; installed licenses retain the upstream terms. Tunix's native
mount/umount/df, dmesg and hardware queries remain authoritative.

Executables use `/usr/bin` or `/usr/sbin`; headers, static development libraries,
pkg-config metadata and manuals use `/usr`. The selected util-linux libraries
are currently static, linked against native Tunix libc. Recovery retains its
independent BusyBox tools. Ordinary port builds inherit the SDK CPU, CET and LTO
policy and GNU Make jobserver. No target executable runs on the build host.

## Portable interfaces

The libc additions include anonymous `tmpfile()` streams, growable
`open_memstream()` output and fixed-buffer `fmemopen()` streams. Memory streams
use ordinary FILE locking and fork coordination entirely in userspace. They have
no kernel descriptor; `fileno()` fails with EBADF. Caller-supplied fixed buffers
are borrowed until close; the caller owns a growable stream's published buffer
after close. Fixed buffers reject overflow rather than growing silently.

Stream scanf shares the existing musl-derived string/numeric parser; native
stdio supplies buffering, locking and one-byte lookahead. `strptime()` uses the
existing C-locale calendar text and UTC/GMT named-zone policy. Other named zones
are rejected; this does not add a timezone database or locale framework.
Sized CPU-mask operations describe userspace bit arrays, not a Linux ABI or new
placement authority. Actual affinity still enforces Tunix's existing ceilings.

The util-linux patch synchronizes the selected object. Its block-device locking
path uses native storage edit sessions for exclusion. Libuuid retains its time-UUID
fallback and status for unsynchronized clock state. Native applications can use
[`flock`](libc-portability.md#program-execution-and-file-locking) on regular files and
directories. Random UUIDs use the existing random provider.
The build does not enable libmount, Linux hardware queries or unrelated tools.

## Validation

`make -j32 test-wave7-tools` and `test-wave7-tools-uefi` build a disposable ext2
root. Real terminal/input services exercise paging/search, colored screen pixels,
job suspend/resume, ed interrupt recovery and cfdisk navigation. Native programs
exercise UUID generation, scripted edits, GPT creation, listing and probing on a
regular disk-image file. Explicit fsync precedes host inspection. Linux sfdisk
independently parses the guest-created GPT, debugfs verifies ed's bytes and e2fsck
checks the outer filesystem. The fixture never edits a host block device.

Native disk names use the [scoped storage broker](storage-capabilities.md).
The adapter retains upstream image-file behavior and performs native table
publication through an explicit validated kernel commit.
`test-storage-tools[-uefi]` separately checks grants, authenticated broker policy,
stale references and real fdisk/sfdisk/cfdisk on disposable AHCI/NVMe media.
Passing these fixtures does not qualify physical media. Native N100 qualification
remains deferred.

A native edit session is consumed by its first potentially effectful commit.
Close/reopen the tool for another session after publication or a stale-layout
refusal. Do not blindly replay a failed write. cfdisk selects Quit after its
successful Write action; sfdisk/fdisk complete their normal write-and-exit path.
