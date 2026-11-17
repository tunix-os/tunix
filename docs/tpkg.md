# Tunix packages {#tpkg}

The same `.tpkg` archive will serve source builds, binary repositories and
live installations. The host-side artifact format and cache are implemented.
The installed database, live installer, dependency solver and signed repositories
are later stages. The existing root image builder still assembles the installed
tree from reviewed port payloads.

```sh
make -j32 port-build PORT=less
make -j32 ports-stage PORTS="less ed"
make -j32 ports-stage PORTS="less ed" TPKG_BINARY_ONLY=1
python3 tools/tpkg.py inspect /path/to/package.tpkg
```

Use the same SDK profile to populate and consume the cache. Demo uses the
production LTO profile. Set `LTO_DEFAULT=1` when building artifacts for demo
from a development workspace. `make demo TPKG_BINARY_ONLY=1` refuses a cache
miss in the selected ports closure. Base system and SDK builds still run as
needed. `TPKG_EXACT=1` selects exact SDK/toolchain builds for image staging.
Explicit `port-build` and `port-test` already use exact builds.

The default host cache is `$XDG_CACHE_HOME/tunix/tpkg`, or
`~/.cache/tunix/tpkg` when XDG_CACHE_HOME is unset. Set `TPKG_CACHE_DIR` to
share a cache among build profiles or keep it on a different volume.
Objects live at `objects/<sha256>.tpkg` and are published before lookup
references. Workspace payloads live under `BUILD_DIR/packages`. Reuse
from another workspace verifies the archive digest, then checks its path
graph and payload against the manifest in a private staging directory.
The cache is for artifacts built under the same host trust policy. Digests
detect damage and identify bytes. Repository authentication is a separate
future contract.

## Metadata and selection

Recipe schema `version` remains 1. `package_version` is the upstream
version string, `package_revision` is the nonnegative Tunix packaging
revision, and `package_epoch` allows future version ordering overrides.
Revisions and epochs default to zero. Local fixtures can omit the upstream
version and use `0`. Recipes can declare `runtime_dependencies` and
`build_dependencies` separately. The legacy `dependencies` list populates
both until each port is reviewed. `test_dependencies` and `guest_test`
affect testing. Only the selected runtime closure enters an ordinary image.
The host build currently visits both build and runtime requirements when
selecting binary artifacts.

Archives are zstd-compressed pax tar with a `+MANIFEST.json` first member
and a sorted `root/` payload. The manifest records the versioned identity,
dependencies, source pins, local patch hashes, target, build profile,
provenance keys, paths, modes, hashes and literal symlink/hardlink targets.
Regular files and directories use the system package owner's identity in
the archive. The image builder sets root ownership on publication. Generated
Info indexes belong to the assembled image and stay out of package archives.
`tpkg inspect` displays the manifest. Cache restoration additionally verifies
payload hashes and exact archive membership.

An exact build key covers source and patch pins, recipe build inputs, the
exported SDK, build tooling and the payloads of selected build/runtime
dependencies. Dependency provenance and test-only recipe edits do not
invalidate the same dependency bytes. The build and staging output names
the selected path as an exact build or a compatible binary.

Compatible binary selection requires matching source, recipe, dependency
payloads, target contract and SDK compiler/ISA/LTO profile. It can reuse a
dynamic port across compatible SDK implementation changes. Static executables
also match the SDK's libc archive and CRT bytes. A changed dependency payload
remains a conservative invalidation even when its SONAME stays the same.

## Maintaining the target contract

`tools/tpkg-target.json` declares the reviewed host build target contract
exported in `sdk.json`. Advance the kernel ABI epoch for an incompatible
public syscall, structure or semantic change. Advance the runtime ABI epoch
for an incompatible libc, CRT or loader contract change. Change the CPU
profile when requirements change. Bump package policy when a global packaging
or toolchain change requires rebuilding otherwise compatible binaries.
Package-specific rebuilds should increment that recipe's packaging revision.
An unchanged epoch is a compatibility decision that requires review of
the affected kernel and runtime interfaces. Stage 1 compares contract values
for equality and supports one current ABI profile. Native base-system probing
and versioned dependency resolution belong to later stages.

Future stages qualify native archive/compression, database and solver support,
then introduce local package transactions, signed repositories and upgrades.
Image registration and the unified source/repository command workflow follow.
Native source builds depend on the compiler and build-tool ports.
