# POSIX accounting delivery status

The approved scope is process accounting and `ps` compatibility over native
Tunix APIs, preserving observation ABI v1/v2. It is not whole-OS POSIX conformance.

Original stages 1–3 are implemented: reliable native usage snapshots, exactly-once
collected-child accounting, libc getrusage/times/clock/sysconf(_SC_CLK_TCK), current
process/thread CPU clocks and resolution. The current contracts and validation
are maintained in [process observation](process-observation.md), rather than
repeated as an implementation plan here.

Original stage 4 is implemented: process-bound weak clock references, libc
process/pthread clock lookup, permission/lifetime checks and remote thread
sampling. Its contracts and explicit capacity/token limits are also recorded in
[process observation](process-observation.md).

Original stages 5–7 are implemented: v3 metadata for controlling-terminal
identity, bounded credential-restricted argv, UTC creation time and bounded task
state; POSIX-style `ps` selection and formatting; and host/production validation.
`top` retains its native interval display. The supported fields, explicit
unavailable values, command limits and validation results are maintained in
[process observation](process-observation.md#v3-metadata-and-posix-style-ps).
The approved delivery sequence is complete within that documented subset.

CPU timers, clock setting, CPU-time resource limits, peak RSS and additional
BSD/Linux rusage fields are separate extensions. Do not advertise complete POSIX
CPU-time options or whole-OS compatibility from this implemented subset.
