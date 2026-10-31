# POSIX accounting delivery status

The approved scope is process accounting and `ps` compatibility over native
Tunix APIs, preserving observation ABI v1/v2. It is not whole-OS POSIX conformance.

Original stages 1–3 are implemented: reliable native usage snapshots, exactly-once
collected-child accounting, libc getrusage/times/clock/sysconf(_SC_CLK_TCK), current
process/thread CPU clocks and resolution. The current contracts and validation
are maintained in [process observation](process-observation.md), rather than
repeated as an implementation plan here.

The remaining approved delivery groups are:

1. Original stage 4: safe `clock_getcpuclockid` and `pthread_getcpuclockid` lookup,
   with generation/lifetime and permission checks. Preserve the 32-bit clockid_t
   ABI and avoid indefinitely pinning an object per lookup. Document and commit.
2. Original stages 5–7: versioned observation metadata for controlling-terminal
   identity and standard output fields, POSIX `ps` selection/formatting, and the
   associated validation matrix. Define bounded argument disclosure policy and
   meaningful EEVDF fields; do not fabricate missing statistics. Document and
   commit after sequential production and required service profile checks.

CPU timers, clock setting, CPU-time resource limits, peak RSS and additional
BSD/Linux rusage fields are separate extensions; do not advertise a complete
POSIX CPU-time option or full compatibility from the implemented subset.
