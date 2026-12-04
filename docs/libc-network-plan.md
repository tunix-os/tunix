# Libc expansion and networking work plan

Implementation note; not part of the Doxygen navigation. Approved scope for the
current work has completed Stage 5. Stage 6's implementation plan is recorded as
a scalable FreeBSD-derived service with io_uring-inspired native NIC queues.
Multiple independently admitted NIC driver instances are part of the initial
design, with per-interface authority, queues, routing and retirement.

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

## Stage 4

Implementation is in place: FreeBSD-derived Fortuna and consolidated crypto,
random devices and APIs, secure allocator/temp-name seeds, and spawn APIs.
The user approved RDRAND fallback when RDSEED is absent after the 9950X exposed
RDRAND but no RDSEED. Source trust, lifecycle and compatibility contracts live in
[randomness](random.md), [provenance](crypto-provenance.md), and [spawn](spawn.md).

Validation: full host suite, cryptographic differential/sanitizer tests, full
userspace, required MWAITX, AUTO, masked waits/AVX-512, required MWAITX UEFI,
entropy-disabled boot and the production BusyBox ext2 root passed. Doxygen
builds without warnings. Final strengthened SIMD/copy-fault tests passed on
BIOS/UEFI and with AVX-512 masked. Pinned 9950X primitive/state-save measurements
are retained under build/crypto-bench and are not guest syscall or Intel results.
No networking implementation is part of this stage.

## Stage 5

Internet address headers, conversions and numeric resolver operations are
implemented. Contracts and explicit provider limits live in
[network addresses](network-addresses.md). IPv6 numeric support does not imply
IPv6 packet support. No Internet socket stubs are exposed as working transports.

Validation: host suite, ASan/UBSan API and partial-allocation tests, 50,000
conversion differential rounds with guard pages, live userspace, required MWAITX
UEFI service execution, and production BusyBox ext2 root passed on the 9950X.
Doxygen builds without warnings. This is not protocol or native NIC qualification.

## Subsequent stage

6. Service-backed Internet sockets and hostname resolution through network-srv.
   NIC driver retains device transport; network-srv owns protocol/routing state.
   Kernel owns FD authority, readiness, lifetime and mediated fallback. Explicit
   scoped delegation replaces the NIC endpoint's current UID-0 client restriction.

The user expanded Stage 6 to a many-threaded native FreeBSD-derived stack,
initially ARP, IPv4, TCP, UDP and ICMP. The [service proposal](network-service-plan.md)
supersedes the initial lwIP recommendation and defines N0–N8 milestones. DNS and
other resolver-provider work remain deferred beyond the initial protocol scope.

## Future validation guidance

Retain host sanitizer/differential cases and native guard-page, overlap, signal and
extended-state tests. Validate static PIE, dynamic ELF and dlopen independently.
Use sequential two-vCPU performance VMs with verified affinity; compare N100 and
9950X, including same/split LLC transfer. These hosts do not establish optimum
thresholds on all Zen 3/Tiger Lake machines. Preserve reproducible evidence.

References: musl src/string and src/network; FreeBSD simd(7); glibc
sysdeps/x86_64/multiarch and its Indirect Functions and Hardware Capability
Tunables manual chapters. POSIX specifications define portable semantics.
