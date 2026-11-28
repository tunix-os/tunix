# Structured kernel log delivery

The native v1 descriptor API and `/bin/dmesg` are implemented. See
hardware-observation.md for the larger sequence.

Retain bounded structured records in one early ring and per-CPU runtime rings.
Records carry CPU, local sequence, severity, component, message, timestamp validity,
truncation and loss. Writers allocate nothing and never acquire a reader-owned
lock: a contended ring drops the record and counts the loss. Ordinary
process-context mirroring writes directly to the console. ACPI interrupt
messages enter the same structured rings, with a worker mirroring them after
interrupt return. They share configured retention and standard loss reporting.
Fatal/NMI output never waits on ordinary log state.
The native API keeps timestamp validity explicit. `dmesg` displays untimed
early-boot messages as `[0.000000]`; other unqualified clocks display `[time unknown]`.
Qualified common-TSC time permits approximate merge order, not causality.

A native root-only open returns a read-only, mandatory-CLOEXEC descriptor. Reads
recheck effective UID; entering capability mode cannot create ambient log access.
Snapshot mode captures per-ring ends at open and reaches EOF; follow mode waits
for later records and supports nonblocking read/poll. Descriptor inheritance is
ordinary open-file-description sharing, with serialized consumption and no
consumption on failed copyout. Records are copied into bounded kernel staging
before user access; no ring or descriptor-table lock survives copyout/wait.

A worker coalesces readiness notifications. Appending a record never walks poll
subscribers or takes their locks. Readers may overrun: report overwritten records
and contention losses explicitly, including after snapshot creation. Opening a
view does not pin ring slots or stop writers. Each open funds its own cursors under normal descriptor admission.

Native dmesg gathers a bounded snapshot and sorts timestamped records with stable
CPU/sequence tie breaks. Unknown-time early records retain ring order. Follow uses
a bounded reorder window, flushes on a deadline, and identifies records arriving
behind its emitted time watermark. It never promises strict cross-CPU ordering.
Messages are escaped for terminal safety; arbitrary kernel bytes must not become
terminal control instructions. There is no destructive clear/write-log API.

## Bounds and operation

`include/tunix/kernel_log.h` defines the fixed record and `tunix_log_open`.
The early ring has 128 slots. Each online CPU gets 128 runtime slots by default.
Use the GRUB parameter `log_buf_len` or build with
`make disk-uefi KERNEL_LOG_BUF_LEN=4M` to grow runtime retention. Like Linux,
requests round up to a power of two and clamp at 2 GiB. Tunix splits the
budget evenly into whole per-CPU record slots and retains its baseline capacity
when the requested allocation fails. [Linux printk buffer sizing](https://github.com/torvalds/linux/blob/v6.12/kernel/printk/printk.c)

A record holds up to 32 component bytes and 384 message bytes. Readers get one complete record per read; short buffers fail
with EMSGSIZE, and nonblocking empty follow reads fail with EAGAIN. A snapshot's
ends are captured independently, not as one global atomic instant. Duplicated
or inherited descriptors share consumption; new opens have independent cursors.
No transfer right is granted. Already-open views remain subject to effective-UID
checks. Capability mode prevents new ambient opens, but does not revoke existing
explicit descriptor authority.

`LOG_LEVEL` selects retained structured KLOG severity. `LOG_MIRROR=0` suppresses
ordinary KLOG console output without disabling retention; its default is 1.
Unstructured printf, fatal output and userspace output are not captured by this
API. NMI/MC/DF fatal output keeps its independent emergency path. The existing
diagnostic RAM transcript serves a different purpose and remains unchanged.

The notification worker checks follow-view cursor changes every 10 ms while
any follow view exists. Deferred mirroring also wakes that worker and uses
an independent console cursor. The 10-ms follow interval coalesces reader
notifications under normal scheduling. Log writers never wait for reader-owned locks, though
contended loss accounting uses an atomic saturating update. Per-ring sequence
numbers never wrap. Timestamps use qualified common-TSC nanoseconds; otherwise
they remain explicitly unknown.
[Linux deferred console output](https://github.com/torvalds/linux/blob/v6.12/kernel/printk/printk.c#L4239-L4277)

`dmesg` grows its sorting buffer to hold the snapshot. `dmesg -w` (also
`--follow`) uses at most 256 records and a 10-ms reorder interval. Capacity flushes
may shorten that interval. Loss/unknown-time records sort before timestamped
records; timestamp ties use ring/sequence/arrival order. Later batches below the
emitted timestamp watermark are marked `[late]`. Control bytes and non-ASCII
bytes are escaped, so messages cannot inject terminal commands. Filtering and
JSON output are not implemented.

Severity tags use the same palette as kernel console output: bright red errors,
yellow warnings, light cyan information, light green debug and dark gray trace.
Colors default on for terminal output. `--color=always` preserves them through a
pipe (for example `dmesg --color=always | less -R`); `--color=never` disables them.
Only trusted severity tags emit SGR codes; component/message controls remain
escaped. `--record FILE` always writes plain text, including with a color option.
The early-boot zero display does not mark the underlying timestamp as valid or
change merge ordering.

`dmesg -H` (`--human`) prints a calendar marker when the minute changes and
relative deltas within that minute. Calendar conversion uses the realtime and
monotonic clocks sampled at launch. Records with unavailable calendar conversion
use monotonic output. On a terminal, snapshots open the installed `less` pager
automatically. `-P` (`--nopager`), follow mode and redirected output stream
directly. The recovery BusyBox pager displays plain text.

## Validation

`make test-log-ring` exercises wraparound, snapshot overruns, failed-copyout retry
and concurrent append/read loss accounting under ASan/UBSan. The production
formatter is shared with the console; `test-kernel-log-command` exercises actual
command parsing/rendering with native records through host pipes. It checks
ordering, control escaping, loss/truncation, follow EOF and malformed records.
Both are in `make test`.

`test-kernel-log` and `test-kernel-log-uefi` run production process tests with a
bounded test-only notification source (`LOG_TEST=1`). They exercise permissions,
CLOEXEC/rights, quota cleanup, snapshot EOF, failed copyout, nonblocking follow,
poll wakeup and actual `/bin/dmesg` execution. Normal builds have no test source.
Repeat with `LOG_MIRROR=0` to prove delivery independent of console mirroring.
These are emulator functional checks; they do not establish logging throughput
or native-hardware latency.

The 9950X validation passed BIOS/UEFI live tests, a BIOS LOG_MIRROR=0 run,
the full host suite and AUTO/MWAITX/masked service execution. Evidence is under
`build/kernel-log-{uefi,no-mirror,full-host,service,host}.log`. Native N100 logging
was outside that stage. Later [native disk logging](n100-hardware.md#usb-disconnect-diagnostics-and-power-button-policy-2026-11-04)
qualified the file-backed collector described below.

## File-backed diagnostic capture

`dmesg --record FILE` follows the same structured stream and ordering rules,
creates a new mode-0600 file exclusively with `O_NOFOLLOW`, and flushes stdio plus
`fsync` after each nonempty batch. It stops on output failure or before its 4-MiB
limit; it never overwrites or rotates an existing file. Errors go to stderr, not
back into the kernel log. The collector runs entirely in userspace, outside IRQ,
console and kernel log locks. Fatal/unstructured messages remain outside this API.

`LOG_DISK=1 ROOT_DISK=1` starts this collector from init after disk-root activation and required fstab mounts succeed. It uses the authenticated build's `/recovery/bin/dmesg` and picks the first
unused `/var/log/kernel-00.log` through `kernel-15.log`. All sixteen occupied means
no collector is started: archive/remove old logs explicitly. Ordinary profiles
default off; `n100-root-uefi` enables it. No test workload is enabled by logging.

After a clean reboot into Linux, verify the TUNIX partition is unmounted and
check ext2 before reading its logs with debugfs or a read-only mount. Transfer
only the selected log to the development host. Forced reset may lose the final
unflushed batch or leave ext2 needing recovery; this is not a crash dump or a
power-loss guarantee. Screenshots still cover early boot and storage failures.

A successful read-only `e2fsck -fn` proves structural consistency for the checks
it ran, but does not clear the unclean flag left by a forced reset. Before a
new writable Tunix boot, use an offline checking/repair workflow and explicitly
verify the ext2 superblock clean state. Do not bypass Tunix's dirty-volume refusal.
