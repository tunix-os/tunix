# Fast clocks

For elapsed time, use `CLOCK_MONOTONIC`. For a calendar timestamp, use `CLOCK_REALTIME`, which applies a UTC anchor to the running clock.

| Condition | How libc serves `clock_gettime` |
| --- | --- |
| Qualified common invariant TSC, fast reads enabled | Monotonic and realtime read the kernel-owned publication in userspace. Both sides use the same clocksource and UTC anchor. |
| Publication absent, fast reads disabled or clocksource unqualified | Read through the syscall. Unqualified realtime uses the reference clock. |
| Other clock ID | Use its syscall path. |
| No valid UTC anchor | Wall time is unavailable until an administrator supplies an anchor. A valid boot RTC supplies the initial anchor. |

## Wall-clock adjustments and SNTP

`clock_settime(CLOCK_REALTIME, ...)` replaces the UTC anchor for both kernel
and fast userspace reads. It requires machine administration or the current
signed account provider applying an [approved time edit](multi-user.md#graphical-administration).
The update leaves monotonic time, clocksource calibration and monotonic
deadlines intact. It changes the running software clock. The hardware RTC is
read during boot.

Absolute realtime waits track the current anchor. `clock_nanosleep` accepts
realtime and monotonic clocks. Relative sleeps use elapsed monotonic time.
Reading the clock through the fast publication and acquiring an available
timed pthread lock both run in userspace. A parked deadline, setting UTC, and
clock reads on an unqualified source use the kernel.

The installed `sntp` client adapts the unicast path from Toybox 0.8.15.
It uses the ordinary network service for IPv4, IPv6 and DNS. A server
argument overrides the saved server. The default is `pool.ntp.org` on UDP port 123.

| Invocation or option | Behavior |
| --- | --- |
| `sntp` | Report the remote time and estimated round-trip delay. |
| `sntp -s` | Step UTC once. Requires administrator authority. |
| `sntp -Ds` | Repeat in the foreground. Wait 1,024 seconds after success or 64 seconds after failure. |
| `-4`, `-6` | Select the address family. |
| `-p`, `-q` | Select the UDP port or suppress successful output, respectively. |

On an IPv4-only boot, the client's retries account for ordinary UDP's
[fragment-ID retirement interval](network-configuration.md#ipv4-id-history-and-recovery).

SNTP uses an unauthenticated server reply and estimates one-way transit from the
round trip. Peer address and an echoed random cookie filter unrelated replies.
Era decoding uses the current clock as a pivot, with 2026 as the fallback when
RTC time is unavailable. This client steps the wall clock in set mode. Frequency
discipline, gradual slew and NTS are outside the current interface.

`make -j32 test-sntp-uefi` exercises default DNS, saved and explicit servers,
IPv4 and IPv6, invalid replies and a clock step against a local peer. The fast-clock
guest tests separately check clock-setting authority, fast/syscall agreement
and monotonic continuity.

## Date and time settings

Open **TVVT Settings → Date & Time**, search for `date time` in the launcher,
or run `tvvt-settings --page datetime`.
Select **Unlock** and authenticate as the logged-in administrator.
**Apply** commits one system-wide edit and locks the page again.

| Setting | Effect |
| --- | --- |
| Time zone | Search the installed IANA locations or select UTC. The service validates the TZif data before replacing `/etc/localtime` with a link under `/usr/share/zoneinfo/`. The UTC instant stays fixed. |
| Clock format | Set the Quickshell clock and Settings preview to 12 or 24 hours. Applications retain control of their own formats. |
| Network time | Start or stop the [supervised SNTP job](daemons.md). The choice survives reboot. Changing its server while enabled restarts the client. A running process alone cannot confirm synchronization. |
| NTP server | Enter one DNS hostname, IPv4 address or IPv6 literal. Omit protocol, port and brackets. |
| Manual date and time | Disable network time and select **Set the date and time manually**. Enter civil time in the selected zone. Use UTC for a skipped or repeated local time at a daylight-saving transition. The change lasts until the next clock adjustment or reboot. |

On a system without the SNTP job, the manual clock still works.
When the job is configured, the service waits for runit to confirm shutdown
before stepping the clock. If an edit fails during publication, reload the
page to see which changes took effect.

The root-owned `/etc/time.conf` holds two optional keys. These are the
defaults when the file is absent.

```ini
format=24
server=pool.ntp.org
```

Use one assignment per line. Duplicate keys, unknown keys and files writable
by group or others are rejected. The separate [system timezone](libc-runtime.md#calendar-conversion-subset)
also applies to non-graphical sessions.

## Publication and ownership

`TU_AT_CLOCK_V1` is represented by `tunix::clock::auxiliary` in
`<tunix/clock_page.hpp>`. Its auxiliary-vector value names a permanent read-only,
nonexecutable page in the process image. Fork inherits the same publication;
exec installs an alias in the replacement image. Threads sharing an address
space share the alias. Generic unmap, mapping hints and permission changes
cannot remove or write it. Backing belongs to the kernel for the boot lifetime;
no device or service authority is involved.

The page contains a version, size, metadata sequence, qualified-source flag,
TSC epoch, nanosecond epoch, UTC anchor and fixed-point conversion
multiplier/shift. Boot publishes the calibration. Runtime UTC updates use the
same sequence protocol, and the selector can be disabled independently.
Readers retry only a bounded number of times before using the syscall.

The v1 header holds the first 32 cache-line floors. For larger systems a previously
reserved length field describes additional read-only pages immediately after the
header, with one floor per further CPU. Older libc uses its syscall fallback
when executing beyond the header. Each CPU has a separate cache-line floor. It is the kernel's canonical CPU
floor, not a periodically updated copy.

Kernel reads also retain the existing
thread floor; scheduler accounting samples the outgoing thread before it may
migrate, and samples the incoming thread after installing it as current. Thus
the published destination floor includes the incoming thread's carried floor.
Userspace never writes these values or supplies a time floor to the kernel.

## Read path

Libc samples RDTSCP to select a CPU, loads that CPU's floor, and samples RDTSCP
again. A changed CPU ID retries. The second sample bounds the floor load in time;
using a floor from a CPU visited before migration could otherwise expose a later
unrelated task's value. It then converts the TSC using the kernel's epoch/scale,
clamps to the sampled floor and verifies the metadata sequence. Conversion rejects
unsupported layout, backward epochs and overflow.

No TLS mutation, allocation, global counter or lock is required. Signal handlers
can use the same path. Result copying uses the existing recoverable copy helper,
preserving EFAULT and protection-key handling without an ordinary faulting libc
store. A failed output copy may have modified a prefix, like other checked copies.
The early dynamic loader retains syscall access before auxv/libc startup.

`kern.fast_clock` requests fast reads (default 1); setting 0 selects syscalls.
Setting 1 never overrides common-TSC qualification. In-flight fast reads may
complete during a selector change; following reads use the new selection.
The flag is volatile and restored on reboot.

## Validation

| Qualification | What it checks |
| --- | --- |
| `make test-clock-page` | Conversion, floors and overflow boundaries under ASan/UBSan. |
| `make test-userspace` | Raw/fast/raw clock ordering, read-only mapping, forced migration, signal use, bad outputs, fork/exec and runtime fallback. |
| `FORCE_REFERENCE_CLOCK=1` | Force a genuinely unqualified publication and exercise the reference clock. |
| Service and hardware profiles | Qualify required, AUTO and masked service execution and physical N100 operation separately. |

Each AP must provide 32 correctly ordered IPI brackets within the original
50-us round-trip bound. Up to 128 attempts per AP allow latency-only outliers;
RPC failure, backward sender time or a remote timestamp outside the bracket
reject immediately, including on a late sample. Exhausting the budget retains
the reference clock. Boot logs report accepted/late/attempt counts.
A failed boot qualification keeps the fallback even on
a previously qualified machine; a new fast-clock selector never overrides it.

Local calibration brackets each reference read with TSC samples, using a
bounded sample for the CPU epoch and both endpoints for the LAPIC/TSC rate.
The cross-CPU probe first wakes the AP in the mailbox and then times a shared
request/response while both CPUs are active. Firmware delays and AP wake latency
can be much larger than the actual uncertainty of the clock comparison. The
50-us admission threshold and fallback to the reference clock still apply.
