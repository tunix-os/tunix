# Selected musl implementations

These sources are selected imports from musl 1.2.6. `upstream.json`
records the archive and individual original-file hashes; `COPYRIGHT` retains the
upstream license and authorship notices. Paths in the manifest are upstream paths;
`src/string/` maps to this directory's `string/`.

Tunix supplies public declarations and the private `compat.h` declarations/alias
macro through the C build rule. The upstream rule disables the parentheses-style
and signed-comparison warnings for musl's word-test macros and bounded pointer
differences; other warnings remain errors. No host libc headers or Linux syscall
interfaces are used. Keep upstream formatting for straightforward provenance comparisons.
The native IFUNC primitives in `userspace/libc/memory.cpp` replace the imported
compare/search/length symbols selected out by `mk/userspace.mk`. Unselected
upstream files remain unchanged for provenance; other imported string helpers
call the native primitives. See `docs/libc-primitives.md`.


## mallocng adaptation

`mallocng/` comes from upstream `src/malloc/mallocng/`. Manifest hashes identify
original source bytes; `adapted_files` names files changed locally. `meta.h` and
`aligned_alloc.c` are unmodified. Local `glue.h` replaces the upstream OS/runtime
adapter and uses Tunix mappings, atomic builtins and native lock helpers.

Changes to algorithms are limited to OS adaptation: `malloc.c` removes brk,
uses MAP_ANONYMOUS, and caps metadata-region growth at 8 MiB. `free.c` adds
`malloc_trim` for idle groups. `realloc.c` and `malloc_usable_size.c` are
unmodified. Large moves use the native `mremap` path. Public wrappers in `allocate.cpp` supply overflow-checked
calloc/reallocarray, alignment validation, errno preservation, zero-size realloc
policy and the fork hooks. No musl pthread, TLS or Linux syscall code is imported.
The adapter seeds the metadata cookie through `getentropy`.


## Formatting adaptation

`format/vfprintf.c` adapts upstream `src/stdio/vfprintf.c` to native sinks.
Byte and wide formatting specialize one parser, with shared positional-argument
resolution and numeric arithmetic. Tunix handles stream locks and buffering.
Wide output to a byte-backed stream writes numeric ASCII directly. Wide buffer
output widens those fragments in bounded chunks.
The hex-digit table includes its unused terminating NUL for GCC 15 diagnostics.

The exponent cursor starts at its empty end position to avoid a GCC LTO
maybe-uninitialized diagnostic; exponent-producing branches still set it normally.
The sink carries a snapshot of LC_CTYPE for `%lc` and `%ls`, which use the native
scalar encoder and stop precision truncation at character boundaries. Invalid
scalars fail with EILSEQ. `format_impl.h` supplies compiler floating classification.
The rule suppresses the intentional upstream switch-fallthrough warning for
these objects.

`format/frexpl.c` and `format/scalbn.c` come from `src/math/`; only the private
header and symbol names change. The local header fixes the native x86-64 SysV
long-double layout and normal SSE expression-evaluation contract. These are
private formatter dependencies, not a complete public math library. Original
hashes and adapted-file names are recorded in the manifest; COPYRIGHT applies.


## Floating scanner adaptation

`scan/floatscan.c` comes from `src/internal/floatscan.c`; `fmodl.c` and `scalbnl.c`
come from `src/math/`. Original hashes and adapted files are in the manifest.
Local `scan_impl.h` supplies a NUL-bounded string cursor, private symbol names,
and the existing native floating layout. `strtox.c` is the Tunix adapter; public
wrappers live in convert.cpp. No musl FILE implementation is imported.

The scanner algorithm is retained except that decimal/hexadecimal final zero
results explicitly retain the input sign: bias cancellation under directed
rounding could otherwise produce negative zero for positive input. The host
comparison covers that correction in all four rounding modes. Math helpers only
change headers/symbol names and remain private, not public libm APIs.


## Sorting/search adaptation

`sort/` imports src/stdlib/qsort.c, qsort_nr.c and bsearch.c. The latter two
remain unmodified. The smoothsort implementation replaces the internal atomic
header's trailing-zero helper with a compiler builtin while retaining its zero
sentinel. The cycle helper clears its temporary scratch pointer before return;
GCC 15 otherwise diagnoses the local array address retained in caller scratch.
Original hashes and adapted-file names are recorded in upstream.json. The
algorithm uses bounded stack storage and no allocator; native disassembly uses
TZCNT. No workload speedup over another sort has been measured.

## Calendar adaptation

`time/` imports the Gregorian conversion helpers, strftime and strptime from src/time.
strptime uses the same private C-locale text table and accepts UTC/GMT for %Z;
geographical timezones are refused because Tunix has no zone database yet.
Original file hashes and adapted-file names are in upstream.json. Private symbol
names come from the local time_impl.h; the year/month helpers add that include.
The tm-to-seconds helper widens `tm_mday - 1` before subtraction so INT_MIN can
normalize without signed overflow. The core seconds-to-calendar algorithm is
unchanged. Native wrappers publish results only after successful conversion.

strftime retains the upstream parser, ISO-week calculation and bounded-output
algorithm. Its locale lookup uses immutable C calendar strings in time_impl.h.
The native locale API publishes the same calendar conventions. Native tm field
names replace musl's internal aliases, and the caller-supplied zone label is used
for %Z. Tunix supplies gmtime/localtime/timegm/mktime/difftime wrappers and
thread-local storage separately. Current-time acquisition and timezone database
loading are not part of this import.


## Pattern and string helpers

`pattern/` imports src/regex/{fnmatch,regcomp,regexec,regerror,tre-mem}.c and
its private tre.h. Public fnmatch.h/regex.h live in userspace/include; regex.h
replaces musl's generated types with native stddef.h and x86-64 regoff_t.
The algorithms are retained, including upstream TRE license notices.
Private fnmatch_compat.h replaces wide/locale headers with C/POSIX single-byte
decoding and ASCII classes/case folding; it does not publish wide-character APIs.

UTF-8 bytes are preserved but wildcards operate on bytes, not Unicode characters.
The private matcher decoder has its own symbol name; the public C-locale wide
conversion API rejects non-ASCII sequences independently of this byte matcher.
The regcomp rule suppresses upstream intentional fallthrough warnings; regerror
suppresses its unused regex argument. Host sanitizer and guest cases use the
production implementation.

strtok_r.c and strsep.c are unchanged string imports. strcasestr.c adds strings.h
for the native strncasecmp declaration. Original hashes and adapted-file names
are recorded in upstream.json; these helpers share the existing native compiler
instruction policy, with no new CPU capability dispatch or performance claim.

## Fractional decomposition

`math/modf.c` imports `src/math/modf.c`, replacing its private libm include with
public math/stdint headers. It preserves signed zero, infinities and NaNs through
IEEE-754 bit decomposition; no rounding-mode change, SIMD dispatch, syscall or
host libm is needed. This does not introduce a complete libm.


## Scanning adaptation

`scan/vsscanf.c` adapts musl's scanf parser to native byte and wide cursors.
Both widths share field parsing and numeric conversion. Wide text fields count
scalars and encode narrow assignments in the caller's locale. Native stdio owns
stream locking, buffering and errors. The wide parser keeps one decoded
lookahead locally and restores it to the stream on return. String-to-number
conversion retains its independent string-only rollback semantics.
