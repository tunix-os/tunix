# Storage follow-up stages

Baseline: `aad0fdb` (persistent cache I/O). Approved November 7: finish these
stages autonomously, validate and commit each before continuing. Separate future
projects (AHCI NCQ, a userspace async-I/O ABI and mapped-only asynchronous admission)
are not implied by these performance stages.

1. Read preparation: remove redundant initialization, batch ownership where
   measured, preserve sparse/EOF/error publication; pinned controls and profiling.
2. Ext2 mutation: reduce repeated metadata work using operation-local proofs,
   retaining invalidation and malformed-media checks; measure creation CPU.
3. Overwrite: reduce snapshot/completion overhead without replay or stale cleaning;
   compare enabled/disabled write overlap and validate redirty/pressure behavior.
4. Scaling: add reproducible independent-stream same/split-LLC measurements;
   change locking/queue policy only when measurements justify it.
5. Qualification: repeat relevant filesystem/error/recovery/service tests,
   refresh Linux/FreeBSD comparisons, and attempt N100 physical storage validation
   using the existing documented deployment procedure. Report unavailable hardware
   or reset needs explicitly; never claim QEMU as physical qualification.

Keep performance VMs sequential, two vCPUs, helpers separately pinned, without
concurrent builds. Preserve compact logs, hashes and metrics; retire large fixtures.
Keep ordinary Linux-style buffering and explicit sync semantics. Completed
contracts/results move into vm-cache.md and storage-benchmark.md.

## Progress

Stage 1 complete: hole-only private read initialization; same-image control,
4-GiB profile, host/live/sparse/EOF/filesystem checks passed. Results and contracts
are in storage-benchmark.md and vm-cache.md.

Stage 2 complete: empty private proof-cache withdrawal is constant time; complete
regular writes initialize fresh allocations directly. Poisoned-scratch, rollback,
HTree/concurrency and 1/2/4-KiB live checks passed, with separate 4-GiB control and
profile.

Stage 3 complete: affected-shard version completion and bounded read/write pin
retirement; scalar/default controls, separate profile, host/live checks passed.
Remaining stages: 4–5.

Stage 4 complete: bounded barrier-started independent streams, configurable
verified host affinity and two repeats of the same/split-LLC matrix. All byte/fsck
checks passed. Keep queue policy unchanged: contention profiling, not blind depth
increases, is indicated. Remaining stage: 5.
