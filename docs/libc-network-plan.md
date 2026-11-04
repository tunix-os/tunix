# Libc expansion and networking work plan

Implementation note; not part of the Doxygen navigation. Approved scope for the
current work is stages 0–2. Stages 3–6 remain subsequent work.

## Implementation status

Stage 0 is in progress; IFUNC remains rejected by the current loaders.
The shared loader protection helper now separates RX segment publication from
RELRO sealing, with existing combined callers preserved. The host protection
test covers phase ordering, W^X, holes and syscall failure propagation.

Next: publish usable CPU metadata; design the validated static-PIE startup
handoff (kernel still permits only RELATIVE and seals RELRO); add two-phase
relocation to startup/runtime loaders and track resolved target ownership.
Do not enable IFUNC libc symbols before all three entry paths are qualified.
Stages 1 and 2 have not begun.

## Stage 0: CPU capabilities and ELF IFUNC

Publish versioned userspace-usable CPU capabilities, accounting for enabled
extended state and migration. Keep bootstrap routines independent of IFUNC.
Implement STT_GNU_IFUNC and R_X86_64_IRELATIVE for static PIE, startup dynamic
linking, dlopen and dlsym. All resolvers execute in userspace. Ordinary relocations
precede resolver execution; executable segments become RX before calls and RELRO
is sealed afterward. Keep eager binding, W^X, CET, scope and module lifetime rules.
Resolvers are deterministic/idempotent, without allocation, file I/O, constructor
state, recursive loading or thread creation. Track selected implementation owners
through unload; preserve application quiescence requirements. Test invalid targets,
ordering, feature masks, fork/exec and concurrent runtime loading.

## Stage 1: optimized primitives

Use IFUNC-selected native memory and string routines: memcpy, memmove, memset,
memcmp, memchr, strlen, strnlen, strcmp, strncmp, strchr and strrchr, followed by
related helpers. AVX2/BMI are baseline candidates; optional AVX-512 requires usable
state. Compare tiny/scalar, SIMD and REP strategies, then measured non-temporal
thresholds. No unconditional cache flushing or prefetch. Keep recoverable shared
copies separate until their fault/progress contract is explicitly qualified.
Use capability-based defaults and optional offline tuning, not noisy automatic
boot benchmarking. Tuning can never authorize unsupported instructions.

## Stage 2: porting utilities

Implement memccpy, memmem, strlcpy/strlcat, POSIX strerror_r, getopt_long,
realpath, scandir/alphasort, glob/globfree and broader sysconf/pathconf coverage.
Distinguish POSIX and extension APIs, retain capability/namespace boundaries,
validate overflow and ownership, and document unsupported options explicitly.
Use musl, FreeBSD and glibc as references, preserving provenance for derived code.

## Subsequent stages

3. Native vectored I/O and atomic signal-mask waits: readv/writev, positioned
   variants, pselect/ppoll. Do not emulate atomic operations with separate calls.
4. Reviewed kernel entropy/CSPRNG, getentropy/getrandom/arc4random wrappers,
   posix_spawn/posix_spawnp and their lifecycle/error semantics.
5. Internet address headers and conversion, numeric resolver operations.
6. Service-backed Internet sockets and hostname resolution through network-srv.
   nic-drv retains device transport; network-srv owns protocol/routing state.
   Kernel owns FD authority, readiness, lifetime and mediated fallback. Explicit
   scoped delegation replaces the NIC endpoint's current UID-0 client restriction.

## Validation

Host sanitizer/differential cases and native guard-page, overlap, signal and
extended-state tests. Validate static PIE, dynamic ELF and dlopen independently.
Use sequential two-vCPU performance VMs with verified affinity; compare N100 and
9950X, including same/split LLC transfer. These hosts do not establish optimum
thresholds on all Zen 3/Tiger Lake machines. Preserve reproducible evidence.

References: musl src/string and src/network; FreeBSD simd(7); glibc
sysdeps/x86_64/multiarch and its Indirect Functions and Hardware Capability
Tunables manual chapters. POSIX specifications define portable semantics.
