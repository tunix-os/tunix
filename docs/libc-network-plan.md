# Libc expansion and networking work plan

Implementation note; not part of the Doxygen navigation. Approved scope for the
current work includes Stage 3. Stage 4 requires design review before implementation.

## Completed stages 0–2

- Stage 0: usable common CPU capabilities; userspace IFUNC/IRELATIVE resolution
  for static PIE, startup dynamic linking and runtime loading; selected-code
  lifetime edges and phased RX/RELRO protection. Init and native ports use PIE.
- Stage 1: scalar/AVX2 primitives, optional AVX-512 bulk paths and FSRM short
  copies; page-safe searches, guard/overlap tests and a pinned host benchmark.
- Stage 2: binary/string helpers, POSIX strerror_r, getopt_long, realpath,
  scandir/alphasort, glob/globfree and native configuration queries.

Contracts and deliberate limits are now in [runtime loading](runtime-loader.md)
and [libc primitives](libc-primitives.md), rather than unfinished implementation
instructions here. No networking layer was added.

Validation on the 9950X: full host `make test`; focused loader/protection/memory
and native compiler tests; full userspace; required MWAITX, AUTO and masked
service runs; required MWAITX UEFI; BusyBox default, ext2 root and USB shell;
writable ext2 symlink/glob/scandir tests; zero-warning Doxygen build. Masked
coverage disabled AVX-512, FSRM and hardware user waits. Required MWAITX showed
actual worker/dispatcher attempts and no PAUSE fallback. Final UEFI also covered
invalid IFUNC results and default-scope lookup followed by actual finalization.

Host copy measurements are retained under build/libc-memory-9950x.csv with
metadata beside it. They are not guest/service latency results or Intel hardware
qualification. Native N100 performance measurements, broader workload tuning and
optional persistent tuning profiles are follow-up optimization work, not a
prerequisite for correctness or permission to enable unsupported instructions.

## Stage 3

Implemented readv/writev/preadv/pwritev as single kernel VFS operations over
validated vector metadata, plus ppoll/pselect with kernel-owned temporary masks.
Normal userspace, required MWAITX, AUTO, masked waits, required MWAITX UEFI,
and positioned ext2 regressions pass. Full host tests, the installed BusyBox
ext2-root regression and a zero-warning Doxygen build also pass. The accounting regression now
prefaults executable text before exact RSS comparisons; an instruction-page
fault had incorrectly appeared to be COW resident growth after a link-layout change.

## Stage 4 proposal — review before implementation

The user selected adaptation of FreeBSD Fortuna, including `/dev/random` and
`/dev/urandom`. Mersenne Twister is excluded from security-sensitive randomness.
This section records the proposed integration, not implemented functionality.

1. **Upstream construction.** Pin and record a reviewed FreeBSD revision and
   retain its BSD notices. Adapt Fortuna's 32 SHA-256 accumulation pools,
   exponential pool-selection schedule, reseed pacing, ChaCha20 generator,
   counter reservation and rekeying rules. Keep the upstream concurrent-read
   approach: reserve output and rekey under a short lock, generate privately
   after unlocking. Do not replace this with an independently designed PRNG.
   The reference inspected is FreeBSD `releng/14.3`,
   `sys/dev/random/fortuna.c`; select the exact audited commit during adaptation.
2. **Entropy admission.** Use bounded, carry-checked RDSEED acquisition as the
   initial trusted source on supported hardware. Mix RDRAND as an additional
   source, without treating the two instructions as independent hardware trust
   roots. Mix clocks/device timing as supplemental input; neither timestamps,
   predictable counters nor unprivileged writes can establish initial readiness.
   Require a conservative minimum of successful hardware seed material before
   publishing readiness, independently of Fortuna's accumulated byte count.
   Missing/failing trusted sources leave the generator unready, with bounded
   collection retries and explicit diagnostics rather than clock-only output.
   No persistent seed file is required initially; VM snapshot/clone reseeding
   needs explicit generation-change support before it can be claimed safe.
3. **Kernel ownership and acceleration.** Kernel state owns readiness, reseeding
   and output allocation. IRQ collection is bounded and allocation-free, with
   mixing deferred to thread context. No user copies or waits under generator
   locks. Keep ordinary kernel code GPR-only; isolate accelerated ChaCha20/hash
   routines behind an explicit extended-state save/restore scope with bounded
   nonpreemptible chunks and no allocation, faults or waits inside it. First
   qualify the scalar construction, then compare AVX2 and optional AVX-512
   routines against identical vectors, including interrupted-user-state tests.
   Select only supported implementations with measured crossover thresholds;
   optional SIMD never changes the cryptographic construction or readiness.
4. **Devices and APIs.** Both device nodes use the same seeded CSPRNG and wait
   for initial readiness; neither supplies weak early output. Support blocking,
   O_NONBLOCK/EAGAIN and poll readiness through ordinary VFS paths, including
   vectors. Device writes may mix supplemental data but never credit readiness.
   Provide getrandom with documented flags, partial-read/signal semantics and
   small-request guarantees, getentropy's 256-byte exact-result interface, and
   arc4random/arc4random_buf/arc4random_uniform with unbiased range reduction.
   Initially arc4random uses kernel-generated bytes, avoiding duplicated cached
   secrets and stale locks across raw fork, exec and CLONE_VM. Userspace caching
   is a separate optimization requiring explicit lifecycle support. Impossible
   failures in no-error-return interfaces fail closed rather than returning
   predictable bytes. Audit existing pseudo-random uses and migrate security
   consumers where initialization order permits, documenting remaining limits.
5. **Spawn APIs (also part of Stage 4).** Add posix_spawn/posix_spawnp with bounded
   file actions and supported attributes, fork/exec and a CLOEXEC error channel.
   Preserve namespace, credential, capability and signed-role rules. Return
   errors directly; reject unsupported attributes. Do not introduce vfork or
   shared-address-space shortcuts as part of this implementation.
6. **Validation.** Use upstream differential/known-answer tests, pool schedule,
   rekey/counter boundary and concurrent allocation tests, forced entropy-source
   failures, initial-readiness/nonblocking/signal/copy-fault tests, device poll
   and vectored I/O, fork/exec tests and register-state preservation. Test spawn
   file actions, PATH lookup and error delivery. Run host tests, live BIOS/UEFI,
   required/AUTO/masked service profiles and the installed BusyBox root. Random
   output statistical tests are diagnostics, not evidence of cryptographic
   security. Keep adaptation provenance and deliberate upstream differences.

References: [FreeBSD Fortuna source](https://github.com/freebsd/freebsd-src/blob/releng/14.3/sys/dev/random/fortuna.c),
[FreeBSD random(4)](https://man.freebsd.org/cgi/man.cgi?query=random&sektion=4),
[FreeBSD getrandom(2)](https://man.freebsd.org/cgi/man.cgi?query=getrandom&sektion=2),
and [OpenBSD getentropy(2)](https://man.openbsd.org/getentropy.2).

## Subsequent stages

4. Reviewed kernel entropy/CSPRNG, getentropy/getrandom/arc4random wrappers,
   posix_spawn/posix_spawnp and their lifecycle/error semantics.
5. Internet address headers and conversion, numeric resolver operations.
6. Service-backed Internet sockets and hostname resolution through network-srv.
   nic-drv retains device transport; network-srv owns protocol/routing state.
   Kernel owns FD authority, readiness, lifetime and mediated fallback. Explicit
   scoped delegation replaces the NIC endpoint's current UID-0 client restriction.

## Future validation guidance

Retain host sanitizer/differential cases and native guard-page, overlap, signal and
extended-state tests. Validate static PIE, dynamic ELF and dlopen independently.
Use sequential two-vCPU performance VMs with verified affinity; compare N100 and
9950X, including same/split LLC transfer. These hosts do not establish optimum
thresholds on all Zen 3/Tiger Lake machines. Preserve reproducible evidence.

References: musl src/string and src/network; FreeBSD simd(7); glibc
sysdeps/x86_64/multiarch and its Indirect Functions and Hardware Capability
Tunables manual chapters. POSIX specifications define portable semantics.
