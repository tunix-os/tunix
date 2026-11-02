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

The remaining approved delivery group is original stages 5–7: versioned metadata
for controlling-terminal identity and standard output fields, POSIX `ps`
selection/formatting, and the associated validation matrix. Define bounded
argument disclosure and meaningful EEVDF fields; do not fabricate missing
statistics. Document and commit after sequential production and required
service profile checks.

CPU timers, clock setting, CPU-time resource limits, peak RSS and additional
BSD/Linux rusage fields are separate extensions. Do not advertise complete POSIX
CPU-time options or whole-OS compatibility from this implemented subset.
