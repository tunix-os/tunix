# Tunix packages {#tpkg}

The same `.tpkg` archive serves source builds, signed binary repositories and
live installations. The host build cache and image builder share the archive
format. The native `tpkg` command manages packages added to its installed
database on a local ext2 root.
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
identify exact bytes. Signed binary repositories authenticate releases across
trust boundaries.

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
the affected kernel and runtime interfaces. The host cache and native installer
compare the current target contract for equality. The solver compares package
versions only after target admission.

## Source commands and lockfiles

Run the host frontend from a Tunix checkout with Python, the normal host build
tools and a native SDK exported by `make -j32 sdk`. Use `LTO_DEFAULT=1` when
exporting the SDK for a lockfile you intend to replay with `make demo`.

```sh
python3 tools/tpkg.py ports list
python3 tools/tpkg.py ports sync less tpkg
python3 tools/tpkg.py build -j32 less tpkg
python3 tools/tpkg.py build -j32 --feature zstd.legacy=on zstd
python3 tools/tpkg.py lock create -j32 demo.lock less tpkg
python3 tools/tpkg.py lock show demo.lock
python3 tools/tpkg.py lock stage demo.lock
python3 tools/tpkg.py repo create my-repo --key repo-private.pem --lock demo.lock
make -j32 demo TPKG_LOCK=demo.lock
```

`ports sync` prepares the pinned source closure selected in the local recipes.
Prepared trees are separate from developer checkouts. The source, patch and
build cache rules are the same as the Make targets. `build` and `lock create`
accept repeatable `--feature port.feature=on|off` arguments for Boolean options
declared by a recipe. The resolved choices affect artifact selection and are
recorded in the manifest and lockfile. Supported feature overrides append
configure arguments, Make arguments or compiler flags. A repository snapshot
contains one variant per package version.

A lockfile records the selected roots, exact artifact SHA-256 digests and
manifest hashes, source archive or Git pins, patch hashes, feature choices and
SDK runtime identity. It keeps build-only provenance as well as the runtime
selection. `lock create --binary-only` uses the cache and refuses missing
compatible artifacts. `lock stage` and `TPKG_LOCK` replay the exact runtime
archives from the cache with the matching SDK runtime. They need no source
recipes or builds. Transfer the cache objects and matching SDK alongside a
lockfile when moving between hosts. In Make, `TPKG_LOCK` takes precedence over
`PORTS` for both staging and image creation. Set `TPKG_REPLAY_SDK` to use a
retained SDK snapshot independently of the local SDK for base-system builds.

Host-backed source builds are the supported production workflow. Native
source builds depend on a future self-hosted compiler and build-tool
environment.

## Image inventory

`make demo` includes the native manager. A fresh ext2 root assembled with the
ports stage receives the installed SQLite database before formatting. The
image builder registers the selected runtime packages and marks explicitly
selected ports as manual. Build-only dependencies do not enter the inventory.
Recovery files, loaders, generated metadata and shared files that cannot be
assigned to a single port are registered under the protected `tunix-base`
entry. Updates to protected files use coordinated boot image tooling.
The image builder continues checking the full recovery inventory.

For an older matching image, export a trusted registration seed while creating
a separate reference image. Use the same base output, assembled ports,
network and login profile as the original image. The seed output and reference
image paths must be new when using `create`.

```sh
python3 tools/root_image.py create --image build/reference.img --programs build/userspace \
    --shell busybox --packages build/ports-root --package-seed build/registration.json
# On the older Tunix root, with tpkg installed
tpkg register /home/registration.json
```

Registration requires an empty package inventory and checks non-configuration
file bytes, modes and symlink targets before publishing ownership. Existing
configuration edits or intentional deletions retain the vendor comparison
baseline. The database transaction rejects the entire seed if a required file
differs. Registering unmanaged files is always explicit on an existing root.

## Installed database

Build the native initializer with `make -j32 port-build PORT=tpkg`, or include
`tpkg` in the ports staged for a local ext2 root. Run `tpkg init-db` on that
root to create `/var/lib/tpkg/installed.db`. Initialization is repeatable and
requires write access to the database directory. The initializer creates
private database files.

Tpkg uses SQLite's Unix VFS with WAL on local ext2. Initialization verifies
that SQLite actually selected WAL. Journal mode persists with the database.
Writable tpkg connections use `synchronous=FULL` and SQLite's default
automatic checkpoint policy. Independent readers can coexist with one writer.
SQLite's `-shm` index uses Tunix's coherent file-backed shared mappings and
POSIX byte-range locks. Keep the `-wal` beside the database until SQLite
checkpoints it because it can contain committed changes absent from the main
file. SQLite reconstructs the shared index from the WAL after a crash.

## Local package transactions

Stage the `tpkg` port to make the native command available. System database
access in this profile uses the root account. Use a trusted local archive for
`add`, or an explicitly trusted repository key for an authenticated install.

```sh
tpkg init-db
tpkg add /home/example.tpkg /home/example-dependency.tpkg
tpkg info
tpkg files example
tpkg owner /usr/bin/example
tpkg remove example
tpkg purge example
tpkg repair
```

A local add accepts an entire dependency group in one operation. Use
`add --replace` to reinstall or explicitly select a different local version. The package
manifest, target, archive members, hashes, uid/gid, relative paths, directory
ancestry and native ELF properties are checked before publication. Existing
unmanaged files and files owned by unrelated packages cause a conflict.
Packages may share root-owned directories. Removing a package leaves those
directories in place.

Files below `etc/` and explicit `config_files` entries receive configuration
handling. An upgrade replaces an unchanged configuration. It keeps a locally
edited or intentionally removed configuration and writes a changed vendor
version beside it with the `.tpkg-new` suffix. A locally edited review file
requires manual resolution before it can be replaced. Remove retains
configuration ownership and permits a later purge to remove the retained files.

The writer holds a process-owned lock. It synchronizes staged inodes and commits
the publication plan to SQLite before touching installed paths. Each file
publication uses a same-filesystem link and rename of a new inode. The saved
intent and staging links make replay idempotent. Package database updates
commit after the filesystem edits are synchronized. Publication and replay
retain up to eight distinct parent directory descriptors at a time. Siblings
share a directory fence, including replay of an already published name.
Creating a directory also retains its parent. A full batch is synchronized
before reuse and the last batch finishes before intent retirement. Query commands can read
the last committed package inventory while a writer works. After an abrupt
machine stop, run the normal offline ext2 check before mounting the disk, then
run `tpkg repair`. Mutating commands also replay a pending intent before
beginning new work. Each replacement is atomic at its pathname. A group of
package changes may be partly visible until replay finishes.

## Signed binary repositories

Publish a snapshot from the host with a separate Ed25519 release key. Serve the
directory over HTTPS or copy it to a local filesystem.

```sh
openssl genpkey -algorithm ED25519 -out repo-private.pem
openssl pkey -in repo-private.pem -pubout -out repo-public.pem
python3 tools/tpkg_repo.py my-repo repo-private.pem path/to/*.tpkg
```

Copy the trusted public key to Tunix through an independent trusted channel.

```sh
tpkg install --dry-run https://packages.example/my-repo /etc/tpkg/repo-public.pem example
tpkg install https://packages.example/my-repo /etc/tpkg/repo-public.pem example
tpkg upgrade /home/my-repo /etc/tpkg/repo-public.pem
tpkg hold example
tpkg unhold example
tpkg autoremove --dry-run
tpkg autoremove
```

Each invocation selects one repository snapshot and its explicit trust key.
The catalog signature covers the exact manifest, SHA-256 digest and length of
each archive. HTTPS uses libcurl's normal certificate and hostname verification.
The solver reads the authenticated catalog and current installed state. It
handles versioned provides, alternatives, conflicts, replacements and holds
using libsolv. It orders versions by epoch, upstream version and revision using
libsolv's RPM comparison profile. Explicit requests are retained as manual
installs. Autoremove selects unused automatic packages and rechecks the resulting
dependency closure.

Downloaded archives are verified in private files outside the mutation lock.
Tpkg rechecks the installed database generation after reacquiring the lock.
The archive's own manifest must exactly match the signed catalog. Downloads
are limited to 128 archives per transaction in this profile. The signature
authenticates the selected snapshot. Administrators select its location and
key when switching releases.

Recipes can use `runtime_requirements` to publish relations independently
of the host build dependency graph. For example, `example>=1.2|alternate`
accepts either provider and `abi-token=2` declares an exact capability.
Optional `provides`, `conflicts`, `replaces` and `config_files` are arrays.
Existing plain runtime dependency names work without a recipe change.

Each operation uses the explicitly chosen repository. Multi-repository policy,
persistent catalog caching and live generated-file triggers are future
extensions. The image builder regenerates the Info index during assembly.

## Native libraries

The ports expose static development libraries. SQLite provides rollback and
WAL modes with pthread serialization and filesystem synchronization.
Other applications choose their own journal mode. The SQLite CLI, loadable
extensions and SQL math extension are outside this library profile.

Libarchive reads the pax tar and zstd streams produced by the host packer.
The zstd port supplies native encoding and decoding. Libsolv supplies the
core dependency solver used by the native planner. The fixture checks
versioned provider selection and unsatisfiable requests.

`make -j32 test-tpkg-tools` and `test-tpkg-tools-uefi` build a disposable
ext2 root and run the native library fixture. The SQLite tests cover rollback
journal recovery, writer contention, concurrent snapshots, checkpoint progress,
and recovery after killing a writer. The VM is also stopped with both committed
and uncommitted frames in the WAL. Host SQLite verifies the crashed image. After
the standard offline ext2 check, Tunix boots from that disk, checks the recovered
rows and checkpoints the WAL.
The tests also install host-generated archives, refuse ownership and dependency
conflicts, solve upgrades from signed repositories, verify transport and
payload integrity, handle holds and conffiles, and run autoremove. They kill the
installer after its durable intent, then check that repeated repair completes
publication and records file ownership. The lock fixture covers hardlink aliases,
negative ranges, blocking acquisition, signals, fork and retirement.


`make test-tpkg-fences` runs the production replay routine against a disposable
directory tree and SQLite database in a host user namespace. It interrupts
replay immediately before and after every destination fence and checks the
pending intent, contents, inventory and a second repair. The native guest suite
also exercises WAL recovery and offline ext2 verification.

### Keeping a demo package snapshot

On the 9950X, `make -j32 demo-prebuilts` explicitly refreshes the full demo
package lock and the separate static recovery checker lock, and copies their content-addressed artifacts to
`$XDG_DATA_HOME/tunix/prebuilts/demo` (default `~/.local/share/tunix/prebuilts/demo`).
`make -j32 demo-offline` stages this snapshot without building ports. Both
accept `DEMO_PREBUILTS` to select another directory. Kernel and embedded
root builds retain their usual prerequisites. Keep the matching SDK runtime
when transferring a snapshot. Refresh older snapshots once to include `boot-checkers.lock`. Refresh publishes the lock after its objects.

Administrator-approved [capability profiles](capability-profiles.md) use the installed inventory and repository signer identity during upgrades.
