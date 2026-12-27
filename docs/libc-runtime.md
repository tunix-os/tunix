# Libc allocation, streams and conversions

## General libc allocation

`malloc`, `calloc`, `realloc`, `reallocarray`, `free`, `aligned_alloc`,
`memalign`, `posix_memalign`, `strdup` and `strndup` use musl 1.2.6 mallocng with native
mapping and synchronization adapters. Allocations are at least 16-byte aligned;
zero-sized malloc may return an owned pointer. Tunix's `realloc(p, 0)` releases
`p` and returns null. Overflow fails with ENOMEM without releasing the original
allocation. `free` preserves errno; `posix_memalign` returns errors directly and
preserves errno and the output pointer on failure. `aligned_alloc` requires a
nonzero power-of-two alignment and a size that is its multiple. The legacy
`memalign` accepts the same alignments and allows any size.

Mallocng keeps metadata in separate guarded mappings, seeds the cookie with
`getentropy` and reuses idle slots. Small allocations share the allocator
lock. Common frees use upstream atomics.

| Operation | Behavior |
| --- | --- |
| Large `realloc` | Try `mremap`, including in-place growth, before copying. Preserve the allocation on failure. |
| `malloc_usable_size` | Report the requested size, excluding allocator padding. NULL returns zero. |
| `malloc_trim` | Return completely idle groups to the VM, retaining up to the requested spare allowance rounded to groups. Metadata mappings remain reusable. |

Guest tests cover sizes through 1 MiB, copy preservation, zeroing, overflow,
alignment, cross-thread free, concurrent churn and fork while siblings allocate.
The required marker is `userspace: libc allocation/fork passed`.

## Buffered stdio

The native opaque `FILE` layer provides fopen/fdopen/fclose, fread/fwrite,
character and line I/O, getline/getdelim, eight-byte LIFO ungetc pushback, EOF/error indicators,
setvbuf/setbuf, fflush, and 64-bit file positions/seeking. It also provides
freopen, recursive public stream ownership, unlocked byte I/O and opaque buffer
observations; see [portable libc interfaces](libc-portability.md) for contracts
and explicit-input prompt rules. Native stream ownership and I/O are separate
from the upstream formatting algorithms.

Each stream has its own PAUSE/futex lock and a default 4096-byte buffer;
stderr is unbuffered. Startup probes descriptors before application constructors;
stdout is line buffered on a terminal and fully buffered otherwise. Terminal
read APIs flush line-buffered output before acquiring the input stream lock.
Read/write calls serialize a whole operation on a shared stream. setvbuf is
supported before the first I/O operation; a caller-provided buffer remains
caller-owned until close. At least one pushed-back byte is supported.

fdopen takes descriptor ownership only on success. fopen uses real native open
flags; it cannot create or truncate immutable regular files. Buffered input
positions account for read-ahead and pushback. fflush on seekable input restores
the descriptor position; on nonseekable input with unread bytes it returns
ESPIPE and retains those bytes. Failed writes retain the unwritten buffered
suffix for clearerr/fflush retry. EOF and error state are independent.

The ordinary lock order is registry -> stream -> allocator. Individual I/O never takes
the registry while holding a stream lock. fclose marks its stream closed before
removing it from the registry. Fork acquires the registry and all stream locks,
then the allocator; this can wait for an outstanding blocking I/O operation.

Applications must arrange for such operations to complete before forking. This
is not cancellation-safe stdio or an async-signal-safe API. The child repairs
lock wait state before application atfork callbacks. Buffer contents survive
fork unchanged: callers should flush before fork when duplicate output is
unwanted. exit flushes streams after atexit callbacks; _exit and exec do not.

The guest marker `userspace: libc stdio/fork passed` covers embedded files,
line buffering, dynamic lines, offsets, EOF/pushback, nonblocking flush retry,
exit flushing, copied fork buffers and concurrent stream/fork recovery.

## Formatting and integer conversions

printf/fprintf/sprintf/snprintf and their va_list variants share musl 1.2.6's
formatting engine behind a native output callback. This includes integer length
modifiers, width/precision, positional arguments (up to NL_ARGMAX=9), %n, %m,
and double/long-double decimal and hexadecimal output. Native snprintf reports
the required size and terminates nonempty output buffers even when truncated;
capacities above INT_MAX fail with EOVERFLOW. sprintf remains caller-bounded.
perror and strerror provide static English C-locale diagnostics.

The initial formatting locale is C: the decimal separator is a period, and
wide-character output accepts ASCII, rejecting other values with EILSEQ.
This does not provide a general multibyte or wide-stream library. Private
frexpl/scalbn helpers retain musl's arithmetic using the native x87 long-double
layout. They run only in userspace and honor the existing SIMD/state build
policy, including forced FXSAVE. No host libm is linked into the guest.

vfprintf holds one stream lock for the complete call. A 256-byte stack buffer
coalesces fragments within an unbuffered operation; it flushes before returning.
This avoids per-fragment writes without changing buffering across calls. It is
an implementation choice, not yet a measured throughput claim. Existing stream
errors remain sticky, while a new call reports its own formatting/write result.
The errno value for %m is preserved across internal lock acquisition.

strtol/strtoul/strtoll/strtoull and strtoimax/strtoumax implement bases 2–36,
base-zero octal/hexadecimal detection, signs, end pointers and saturation with
ERANGE. Invalid bases fail with EINVAL; no-digit input returns zero and the
original pointer without changing errno. C23 binary prefixes are not supported.
atoi/atol/atoll and imaxdiv are also present. The ctype functions use the C locale
and support all unsigned-byte values plus EOF. Stream scanf and locale-specific
conversion variants remain pending.

`make test-libc-format` runs a native x86-64-v3 host differential harness against
the production formatter objects, covering 32,054 cases including random finite
floating-point values and four rounding modes. ASan/UBSan instrument the host
harness; the linked production formatter objects retain their production flags.
Guest tests require `userspace: libc formatting/conversions passed`, including
truncation, positional output, arithmetic limits, all-base round trips, concurrent
format/parse calls and stream errors.

## Floating conversion, environment and C locale

strtof/strtod/strtold and atof use the adapted musl floating scanner with a
string cursor, independent of native FILE storage. Decimal/hexadecimal input,
end pointers, infinities/NaNs, subnormals and directed rounding are supported.
The scanner preserves the input sign when cancellation under directed rounding
produces zero. `make test-libc-scan` compares production objects with host libc
across 32,340 cases; only the host harness is ASan/UBSan-instrumented.

Guest tests
require `userspace: libc floating conversions passed` and exercise guard-page
boundaries, range errors, signed zero and decimal round trips. This does not
provide stream scanf or a complete public math library. Native sscanf/vsscanf
use the same scanner foundations; selected double-precision math is described
with the [Vim port](vim-port.md).

### Environment ownership

Startup publishes `environ` before constructors. Libc serializes environment access and prepares replacement vectors before publication.

| Interface or data | Who owns the storage? |
| --- | --- |
| `setenv` | Libc owns copies. On mutation it reclaims only owned strings no longer referenced by `environ`, accounting for interior pointers. This scan suits small shell environments. |
| `putenv` and application-provided vectors | The application retains ownership. Synchronize buffer changes and direct edits to `environ`. |
| `getenv` | Returns a borrowed pointer. Synchronize users with mutations, including `unsetenv` and `clearenv`. |
| Fork and exec | The environment lock joins fork recovery before stdio and the allocator, and resets in the child. Main's original `envp` stays a startup snapshot. `execve` takes an explicit vector. |

### Locale selection and stream orientation

setlocale supports C (including POSIX) and C.UTF-8 (including C.utf8). Empty-name
selection uses LC_ALL, category variables, and LANG in that order. Mixed LC_ALL
selections can be saved and restored. Localeconv uses C conventions and
strcoll/strxfrm use byte collation. C.UTF-8 changes the wide-character conversion,
classification and width rules described in [portable libc](libc-portability.md).

Login shells export `LANG=C.UTF-8`. Programs select that locale with
`setlocale(LC_ALL, "")`. The separate `libx11-data` package provides keyboard
Compose tables, including `en_US.UTF-8`, for [graphical clients](graphics-render-plan.md#wayland-w8).

`newlocale` and `duplocale` return immutable category combinations. `uselocale`
selects one for the calling thread. Newly created threads start with the global
selection. The explicit-locale interfaces for character classification, case
conversion, collation, error strings, calendar formatting and locale queries
use the supplied locale without switching. Both installed locales share byte
collation, English messages and calendar names.

Wide stream I/O supports `fwide`, wide character and line reads/writes, and
`ungetwc`. The first byte or wide operation establishes orientation. The
stream captures its C or C.UTF-8 encoding when it becomes wide, and
`freopen` resets orientation. On a nonblocking stream, a partial UTF-8
character stays available for retry after an I/O error.

The `fwprintf`, `wprintf`, and `swprintf` families and their `va_list` variants
share the native numeric formatter and positional arguments. In wide formats,
width, precision for strings, return values and `%n` count wide characters.
`%s` decodes using the calling thread's LC_CTYPE. Output to a wide stream uses
the stream's frozen encoding. `swprintf` reserves room for a terminator and
returns a negative value if the result cannot fit.

`fwscanf`, `wscanf`, `swscanf` and their `va_list` variants share the native scanf
parser and numeric conversions. Field widths, Unicode scansets and `%n` operate
on wide input characters. Narrow destinations encode with the calling thread's
LC_CTYPE. The `m` modifier publishes the allocated destination after a match.
A wide input stream retains its own encoding and pushback preserves one complete
lookahead character.

`open_wmemstream` creates a write-only, seekable wide stream with no descriptor.
Writes store `wchar_t` elements directly and seek positions count those elements.
Seeking past the end defers allocation until the next nonempty write, which
zero-fills the gap. `fflush` and `fclose` publish the buffer and the smaller of
its length and the current position. The buffer has a trailing wide NUL at its
full length. `fclose` transfers ownership to the caller.

The byte-oriented printf family honors the calling thread's LC_CTYPE for
`%lc` and `%ls`. Width, precision and return counts use encoded bytes, and
precision stops before a partial UTF-8 character.
The guest marker `userspace: libc environment/locale/fork passed`
covers ownership, aliases, external vectors, locale precedence and mutation
concurrent with fork.

## Sorting and small POSIX helpers

qsort/qsort_r use adapted musl smoothsort, with bounded stack scratch and no heap
allocation; qsort_r uses the context-last calling convention. bsearch uses the
upstream binary search. Guest tests cover duplicate/random/reverse/sorted arrays,
concurrent callers, context forwarding, absent keys, odd record strides and
large records adjacent to guard pages. Preserve the marker
`userspace: libc sorting/search passed`.

Account lookup reads the caller's namespace-local `/etc/passwd` and `/etc/group`.
The immutable bootstrap image contains a locked root description (home `/`, shell
`/bin/sh`); writable roots may supply different records. Names never grant numeric
credentials.

`getpw*`/`getgr*` use per-thread result buffers with pthread-key cleanup;
the `_r` interfaces use caller storage, preserve errno and publish a null result
for absent records. Short buffers return ERANGE without publishing a record.

Enumeration uses process-wide byte cursors and separate per-call streams, with no
account lock across I/O or fork. Restart enumeration after replacing a database.
Malformed records are skipped. Input lines and nonreentrant results grow as
needed. Reentrant lookups return ERANGE when the caller's output buffer is too
small.

`getgrouplist`
deduplicates IDs and reports the required count. `initgroups` stages only the
memberships it finds and commits them through `setgroups`. The kernel supports
the Linux limit of 65,536 supplementary groups. Large sorted group lists share
immutable backing across forks and credential snapshots. Authentication and account
mutation use the separate [account service and console login](multi-user.md).

sleep/usleep use nanosleep and the existing monotonic kernel wait; interrupted
sleep rounds the remaining fraction upward. getpagesize reports the native
4096-byte page size. ttyname_r verifies the descriptor is a terminal and searches
the immutable /dev namespace by file identity; ttyname uses per-thread storage.
These calls neither create a controlling terminal nor add sessions/job control.
abort unblocks SIGABRT, invokes its disposition, and resets/re-raises if a handler
returns or ignores it. Guest tests check lookup ownership, short buffers, missing
accounts, terminal errors, interrupted sleep, and abort termination despite a
blocked, ignored or returning handler. The marker is
`userspace: libc account/sleep/terminal/abort passed`.

Public headers expose supported signal names as preprocessor constants, signed
64-bit time_t/clock_t, and single-byte C-locale MB_CUR_MAX/MB_LEN_MAX.
CLOCK_REALTIME and libc time use a validated boot RTC sample plus monotonic
elapsed time; this does not imply full POSIX time conformance. UTC calendar
conversion is described below.


access/faccessat now use native kernel path/permission checks; see [VFS permissions](vfs.md)
for real/effective IDs and capability confinement. sys/time.h owns timeval,
shared by sys/select.h so either include order is valid. Mode-test constants
describe node encodings without enabling their creation. bcopy uses overlap-safe movement and
bzero clears exactly the requested range. The expanded libc tests include these
helpers and path access.

### Calendar conversion subset

`<time.h>` now provides struct tm, gmtime/gmtime_r, localtime/localtime_r,
timegm/mktime, difftime, strftime and tzset. Gregorian conversion uses selected
musl 1.2.6 arithmetic with signed 64-bit seconds and overflow checking against
struct tm's signed-int year. timegm/mktime normalize out-of-range fields and
publish the normalized result only on success. A valid timestamp of -1 is not
an error; conversion overflow sets EOVERFLOW. Non-reentrant conversion functions
share one result per thread. difftime avoids signed subtraction overflow and
preserves small differences between large timestamps.

Local time uses the first applicable selection below.

| Environment | Selection |
| --- | --- |
| `TZ` unset | [System zone](fast-clock.md#date-and-time-settings) from `/etc/localtime`, or UTC if absent |
| `TZ` empty | UTC |
| Explicit `TZ` | Installed zone, numeric offset or POSIX rule such as `EST5EDT,M3.2.0,M11.1.0` |

DST specifications with omitted dates use the same recurring rule. `mktime`
honors `tm_isdst` for repeated wall times and normalizes gaps forwards when
`tm_isdst` is negative. `tm_gmtoff` reports seconds east of UTC. The environment
snapshot uses the existing fork-safe lock. Converted rules and year transitions
are cached per thread. UTC conversion is independent of TZ.

Geographical names such as `America/New_York` use TZif files installed under
`/usr/share/zoneinfo`. Demo installs the `tzdata` package. Prefix a path with `:`
to request a file explicitly.
Privileged exec images restrict file selection to the system database. Libc
validates a private file snapshot, uses binary search for historic transitions
and interprets the recurring footer for future dates.

Repeated lookups reuse the parsed file in userspace. With `TZ` unset, a
thread doing local conversions checks the system link at most once per
monotonic second. Call `tzset()` to check immediately.
Copy `tm_zone` if retaining it across local conversions on the same thread.
Leap-corrected files return `ENOTSUP`. Recovery images use UTC by default.
`tzset`, `localtime`, `ctime` and `mktime` refresh `tzname`, `timezone` and
`daylight`. These globals describe recurring rules. Use `tm_gmtoff` and `tm_zone`
for a specific geographical timestamp.
[TZif format](https://www.rfc-editor.org/rfc/rfc9636.html)

strftime uses the C locale, including calendar names, composite formats, ISO
week numbers and numeric UTC offsets. It formats supplied timestamps and does
not read a clock. CLOCK_REALTIME and time are provided separately by the
RTC-backed clock path. ITIMER_REAL uses [monotonic deadlines](process-limits.md#process-interval-timers). CLOCK_MONOTONIC retains
its existing meaning.

`make test-libc-time` compares production calendar arithmetic and the formatting
algorithm with host libc over 30,031 cases, including negative and distant dates,
normalization, leap/century boundaries and output buffer limits. Native guest
coverage checks the wrappers, TLS isolation, error rollback and formatting.
The ext2 userspace test also checks TZif history, recurring post-2038 rules,
repeated and skipped wall times, malformed files and snapshot lifetime.


### Working directory buffers

| `getcwd` arguments | Result |
| --- | --- |
| Null buffer, nonzero size | Allocate that capacity. |
| Null buffer, zero size | Allocate storage and grow it on `ERANGE`. |
| Nonnull buffer, zero size | Fail with `EINVAL`. |

The caller frees an allocated result. On failure libc frees intermediate storage
and preserves the kernel error. Native Bash uses this implementation.

## CET-aware nonlocal jumps

setjmp/_setjmp save the x86-64 callee-saved registers, caller RSP/RIP and caller
SSP (RDSSPQ plus the returning frame), without a syscall or allocation.
sigsetjmp additionally queries the current signal mask when requested. The
native jmp_buf/sigjmp_buf layout is shared with the kernel in tunix/jump.h; it is
not glibc ABI-compatible. Headers declare returns_twice and noreturn appropriately.

longjmp/_longjmp/siglongjmp use TU_ARCH_JUMP under arch_prctl. The kernel copies
the complete buffer, validates flags/mask, an executable target RIP, ordinary
user RSP and upward-only stack movement, and an aligned SSP inside the current
task's shadow reservation. It then retires the suffix of active signal frames
crossed by the target SSP, optionally restores the saved mask, and installs the
registers/RSP/SSP as one return-to-user transition. Zero returns as one; other
int values are preserved. Rejected raw requests return EFAULT/EINVAL without
changing continuation state; the public noreturn wrapper traps on failure.

Jump buffers are mutable application storage, not authenticated continuation
capabilities. Bounds checks reject another thread's shadow reservation but do
not prove that a caller frame is still live. Jumping to an expired frame,
concurrently modifying a buffer, crossing C++ nontrivial destructors, or escaping
an interrupted unsafe libc operation remains invalid application behavior. Only
the current ordinary/shadow stack pair is supported: no alternate stacks,
coroutines, stack switching or new unwind-token mechanism is provided. A fork
child can use its inherited live continuation and copied shadow reservation.

The operation never imports user xstate images, writes shadow entries, enables
WRSS, or changes sigreturn validation. Floating-point state and PKRU retain their
values at longjmp invocation; unlike normal sigreturn, abandoned handler state
is not restored from the interrupted image. A handler begins with PKRU zero,
so a jump escaping that handler retains its current permissions. Applications
that later use protection keys must account for this explicitly. Mask-saving
siglongjmp restores the saved mask with SIGKILL/SIGSTOP excluded; a non-saving
jump retains the current mask, including handler-blocked signals. Pending signals
are processed against the installed destination and mask on kernel return.

The required marker `userspace: libc CET nonlocal jumps/signals passed` covers
300-level unwinds, reused buffers, return values, repeated signal escapes beyond
the signal-depth limit, inner-to-outer handler jumps followed by normal sigreturn,
FP-control preservation, cross-thread rejection, malformed raw requests,
concurrent threads and inherited fork continuations. Retain the existing CET
return/store/WRSS faults, forced-xstate, production boot and GPR checks when
changing these paths.

Reference contracts: [POSIX nonlocal jumps](https://pubs.opengroup.org/onlinepubs/9799919799/functions/longjmp.html)
and [Intel instruction reference (RDSSPQ)](https://cdrdv2-public.intel.com/671110/325383-sdm-vol-2abcd.pdf).
