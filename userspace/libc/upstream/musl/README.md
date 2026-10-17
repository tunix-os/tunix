# Selected musl implementations

These string sources are unmodified imports from musl 1.2.6. `upstream.json`
records the archive and individual original-file hashes; `COPYRIGHT` retains the
upstream license and authorship notices. Paths in the manifest are upstream paths;
`src/string/` maps to this directory's `string/`.

Tunix supplies public declarations and the private `compat.h` declarations/alias
macro through the C build rule. The upstream rule disables the parentheses-style and signed-comparison warnings for musl's word-test macros and bounded pointer differences; other warnings remain errors. No host libc headers or Linux syscall interfaces
are used. Keep upstream formatting for straightforward provenance comparisons.
The existing Tunix memory-copy/set/move and strlen implementations remain in use.
