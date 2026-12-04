# Structured kernel log delivery

`/bin/dmesg` reads structured kernel messages through `tunix_log_open` (`include/tunix/kernel_log.h`). Use [hardware observation](hardware-observation.md) for device inventory.

## Bounds and operation

Writers append to the early ring or their CPU's runtime ring without allocating or taking a reader lock. Each record carries a CPU, a nonwrapping local sequence, severity, component, message, timestamp validity and truncation/loss information. Common-TSC timestamps permit an approximate cross-CPU order.

| Reader operation | Contract |
| --- | --- |
| Open | Effective UID zero is required. The descriptor is read-only, mandatory-CLOEXEC and has no transfer right. Capability mode prevents ambient opens. |
| Read | Recheck effective UID. A successful read returns one whole record. A short buffer gives `EMSGSIZE`. Failed copyout leaves the cursor in place. |
| Snapshot | Capture each ring's end independently at open. Reads reach EOF at those ends. |
| Follow | Wait or poll for new records. An empty nonblocking read gives `EAGAIN`. While a follower exists, a worker checks cursor changes every 10 ms. |
| Duplicate or inherit | The open file description serializes consumption across its descriptors. A separate open funds independent cursors. |
| Overrun | Report overwritten records and contended writer drops, including losses after snapshot open. A reader never pins a ring slot. |

The kernel stages the record before copyout and drops ring and descriptor-table locks before copying or waiting. Writers count contention losses with a saturating atomic update. The worker coalesces readiness notifications so appending never walks poll subscribers. The API exposes no destructive clear or write operation.

| Retention or output control | Behavior |
| --- | --- |
| Ring size | 128 early records and 128 runtime records per online CPU by default. Each record holds up to 32 component bytes and 384 message bytes. |
| `log_buf_len` (GRUB), e.g. `make disk-uefi KERNEL_LOG_BUF_LEN=4M` | Round up to a power of two, clamp at 2 GiB, then split into whole record slots per CPU. Allocation failure retains the baseline. |
| `LOG_LEVEL` | Select the structured KLOG severities to retain. |
| `LOG_MIRROR` | Default 1. Setting 0 suppresses ordinary console mirroring while preserving retention. Process-context messages mirror directly. Interrupt-context ACPI messages wake the worker, which mirrors from its own cursor. |
| Emergency and unstructured output | NMI/MC/DF use an independent fatal path. Unstructured printf, userspace output and the diagnostic RAM transcript are outside the record stream. |

Linux references cover [buffer sizing](https://github.com/torvalds/linux/blob/v6.12/kernel/printk/printk.c) and [deferred console output](https://github.com/torvalds/linux/blob/v6.12/kernel/printk/printk.c#L4239-L4277).

### Reading and following the log

| Invocation | Display and ordering |
| --- | --- |
| `dmesg` | Grow the sorting buffer to hold the snapshot. |
| `dmesg -w` or `--follow` | Merge up to 256 records over a 10-ms reorder interval. A full buffer can flush earlier. Mark records older than the emitted timestamp watermark as `[late]`. |
| `dmesg -H` or `--human` | Show a calendar marker when the minute changes and relative deltas within the minute. Sample realtime and monotonic clocks at launch. Use monotonic output if calendar conversion is unavailable. |
| `-P` or `--nopager` | Bypass the installed pager for human-readable terminal snapshots. Follow mode and redirected output also stream directly. The recovery BusyBox pager shows plain text. |
| `--color=always` or `--color=never` | Override automatic terminal coloring. |
| `--record FILE` | Write plain text regardless of color selection. See **File-backed diagnostic capture** below. |

For colored output through a pager, use `dmesg --color=always | less -R`.

Loss and untimed records precede timestamped records. `dmesg` shows early untimed boot records as `[0.000000]` and other unqualified timestamps as `[time unknown]`. Ties use ring, sequence and arrival order.

Only trusted severity tags generate terminal colors. Errors are bright red, warnings yellow, information light cyan, debug light green and trace dark gray. The formatter escapes control and non-ASCII message bytes. Filtering and JSON output are unsupported.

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
