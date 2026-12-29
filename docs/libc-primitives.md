# Libc primitives and porting utilities

Tunix's native implementations preserve the public C/POSIX interfaces while
using its own process, namespace, descriptor and loader contracts. These are
source-port APIs, not Linux binary compatibility. Existing selective musl
imports keep their provenance; the additions described here are native code.

## CPU selection

[ELF IFUNC](runtime-loader.md#indirect-functions) chooses implementations before
application startup. The input is the kernel's usable common CPU feature word,
including enabled extended state, rather than raw CPUID from whichever CPU is
currently running the resolver. Ordinary kernel code remains GPR-only.

| Primitive | Selected implementation | Access boundary |
| --- | --- | --- |
| `memcpy`, `memmove`, `memset` | Scalar fallback or AVX2 bulk loops. AVX-512 F/BW/VL loops are eligible from 256 bytes. FSRM selects REP for copies below 32 bytes. | Copy and fill touch exactly the requested extent. `memmove` preserves overlap. |
| `memcmp`, `memchr`, `strlen`, `strnlen`, `strcmp`, `strncmp`, `strchr`, `strrchr` | AVX2 byte masks and BMI bit scans with unsigned-byte comparison. | Early-terminating searches avoid vector loads across a page boundary, including `memchr` when its bound exceeds the first match. |

There is no automatic boot benchmark, persistent `/etc` tuning, unconditional
prefetch or cache flush. ERMS is published but does not force REP for large
copies. Streaming-store candidates remain benchmark-only; completion fences and
cache reuse can outweigh their benefit. Recoverable shared-memory copies retain
their separate fault/progress implementation; IFUNC does not replace that API.

`make test-libc-memory` checks production candidates against host libc, including
alignments, overlap and guarded strings. `make benchmark-libc-memory-host
LIBC_BENCH_CPU=1` compares scalar, AVX2, REP, AVX-512 and streaming copies on one
pinned host CPU. Run without concurrent builds/VMs. Output is a host microbenchmark,
not a service/guest latency qualification. The initial 9950X run showed AVX-512
helping 256–4096-byte copies, short REP helping 16-byte copies, and REP losing
substantially at 4 MiB. These observations justify a conservative initial policy,
not a universal optimum across Zen 3/Tiger Lake and newer systems. Intel native
performance qualification and richer workload-specific tuning remain future work.

## Additional APIs

| Interface | Contract |
| --- | --- |
| `memccpy`, `memmem` | Bounded binary copying/search, including empty needles. `memmem` uses first-byte SIMD filtering; repetitive worst cases remain quadratic. |
| `strlcpy`, `strlcat` | Return attempted length, terminate when capacity permits. No overlapping input/output. |
| `strerror_r` | POSIX integer result, not GNU's pointer result. Preserves errno; returns ERANGE for insufficient storage and EINVAL for unknown error numbers. |
| `getopt_long` | Unique prefixes, `--name=value`, required/optional arguments and flag outputs. POSIX operand order; no permutation, single-dash long options or `-W` extension. `optind=0` resets state. |
| `realpath` | Current namespace and credentials, symlink expansion, `.`/`..`, trailing-directory checks. NULL output allocates storage; supplied storage needs PATH_MAX bytes. All components must exist. Not a race-free authorization primitive. |
| `scandir`, `alphasort` | Copied entries, optional filter, locale collation (currently C/POSIX). Free each entry and then the vector. Failure releases provisional allocations. |
| `glob`, `globfree` | POSIX flags ERR, MARK, NOSORT, DOOFFS, NOCHECK, APPEND, NOESCAPE; uses native fnmatch and iterative component traversal. No tilde, braces, globstar or alternate-directory extensions. |
| `sysconf` | Page size, clock conversion rate, descriptor/group/argv/key bounds, symlink-loop bound, job control and saved IDs. `_SC_ARG_MAX` follows the soft stack limit. The `ARG_MAX` constant represents the 128 KiB floor. No full POSIX version claim. |
| `pathconf`, `fpathconf` | Validate the path/descriptor through VFS, report path/name limits and no-truncation/restricted-chown policy. Backend-dependent link, pipe and symlink-size limits remain indeterminate. |

Unknown configuration names fail with EINVAL. Recognized indeterminate limits
return -1 with errno unchanged; callers should clear errno before querying.
Paths do not escape capabilities or mount namespaces. These helpers do not add
kernel authority or manufacture Unix metadata for FAT32.

`test-userspace` exercises the new APIs alongside process, TLS, signal, loader,
namespace and service tests. POSIX behavior is guided by the standard interfaces;
reference documentation includes the [glibc long-option contract](https://sourceware.org/glibc/manual/latest/html_node/Getopt-Long-Options.html),
[musl source](https://git.musl-libc.org/cgit/musl/tree/src), and
[FreeBSD SIMD interfaces](https://man.freebsd.org/cgi/man.cgi?query=simd&sektion=7).

## Descriptor-based event loops

Use these interfaces with `poll` or `epoll`. Both support nonblocking and
close-on-exec creation. An empty nonblocking read reports `EAGAIN`.

| Interface | Read semantics |
| --- | --- |
| `<sys/signalfd.h>` | Block the selected signals in every relevant thread. Each read consumes one or more whole `signalfd_siginfo` records from pending signals visible to the reader. After fork, the inherited descriptor observes the child's pending set. |
| `<sys/timerfd.h>` | Arm a monotonic or realtime timer. Each read returns a 64-bit count of elapsed intervals. A discontinuous clock change cancels a realtime timer armed with `TFD_TIMER_ABSTIME \| TFD_TIMER_CANCEL_ON_SET`. The next read reports `ECANCELED`. |

## Vectored I/O and signal-aware waits

`<sys/uio.h>` provides `readv`, `writev`, `preadv` and `pwritev`. The kernel copies
up to 1024 vector descriptors once, rejects totals above SSIZE_MAX and dispatches
one logical VFS operation. Payload copying remains fault-checked. Shared file
positions, append admission, pipe atomicity and socket record boundaries belong
to that operation, not to individual vector elements. Positioned variants do not
change the descriptor's shared offset and reject negative offsets/nonseekable
objects. `IOV_MAX` and `sysconf(_SC_IOV_MAX)` report the bound. This is native
source compatibility; syscall register layouts need not match Linux binaries.

`ppoll` in `<poll.h>` and `pselect` in `<sys/select.h>` accept a const timespec and
optional signal mask. NULL timeout waits indefinitely; NULL mask retains the
current mask. Invalid timespec fields fail EINVAL. Large valid durations saturate
the kernel deadline instead of overflowing. Inputs are not modified, including
on EINTR. The kernel owns mask replacement through readiness subscription and
signal delivery; libc never emulates this with separate sigprocmask calls.

Tests cover segmented/short I/O, zero elements, malformed tables, sum overflow,
sequenced-packet boundaries, concurrent scalar/vector atomic pipe writes,
positioned ext2 I/O, pending and asynchronous signals with SA_RESTART, handler
mask/context restoration, readiness, timeout, invalid descriptors and copyout
failure. `test-userspace` requires the Stage 3 completion marker; `test-ext2-write`
exercises positioned disk operations with persistent-image/e2fsck checks.

## Randomness and process spawning

See [secure randomness](random.md) for Fortuna, random devices and libc APIs,
and [process spawning](spawn.md) for posix_spawn attributes, file actions and limits.

## Internet address utilities

See [network addresses](network-addresses.md) for IPv4/IPv6 conversion, numeric
resolver ownership and errors, and the explicit absence of a name provider.
