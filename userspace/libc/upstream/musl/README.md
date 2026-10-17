# Selected musl implementations

These string sources are unmodified imports from musl 1.2.6. `upstream.json`
records the archive and individual original-file hashes; `COPYRIGHT` retains the
upstream license and authorship notices. Paths in the manifest are upstream paths;
`src/string/` maps to this directory's `string/`.

Tunix supplies public declarations and the private `compat.h` declarations/alias
macro through the C build rule. The upstream rule disables the parentheses-style
and signed-comparison warnings for musl's word-test macros and bounded pointer
differences; other warnings remain errors. No host libc headers or Linux syscall
interfaces are used. Keep upstream formatting for straightforward provenance comparisons.
The existing Tunix memory-copy/set/move and strlen implementations remain in use.


## mallocng adaptation

`mallocng/` comes from upstream `src/malloc/mallocng/`. Manifest hashes identify
original source bytes; `adapted_files` names files changed locally. `meta.h` and
`aligned_alloc.c` are unmodified. Local `glue.h` replaces the upstream OS/runtime
adapter and uses Tunix mappings, atomic builtins and native lock helpers.

Changes to algorithms are limited to OS adaptation: `malloc.c` removes brk,
uses MAP_ANONYMOUS, and caps metadata-region growth at 8 MiB; `free.c` omits the
disabled optional madvise block; `realloc.c` uses the existing copy fallback
instead of mremap. Public wrappers in `allocate.cpp` supply overflow-checked
calloc/reallocarray, alignment validation, errno preservation, zero-size realloc
policy and the fork hooks. No musl pthread, TLS or Linux syscall code is imported.
The metadata cookie currently lacks cryptographic entropy; see docs/userspace.md.
