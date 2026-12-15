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
from a development workspace. Plain `make demo` tries cached packages before
building from source. `make demo TPKG_BINARY_ONLY=1` refuses a cache miss in
either the selected userland closure or the static boot-checker closure.
Base system and SDK builds still run as needed. `TPKG_EXACT=1` selects exact SDK/toolchain builds for image staging.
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
also match the SDK's libc archive and CRT bytes. Local ports can list shared
repository files in `source.files` using `repo_path` and a path within the
prepared source tree. The build records their content hashes. This lets a port
consume private implementation files independently of the exported SDK.
A changed dependency payload triggers revalidation even when its SONAME stays
the same. A staging workspace retains its verified compatible artifacts.
New workspaces can use the shared selection, which remains stable across exact
rebuilds while its cached archive is intact.

The static recovery variants of e2fsprogs and dosfstools are self-contained.
Their recipes opt in to reuse across SDK implementation changes with
`standalone_static_feature`. The manifest retains the exact SDK and static
runtime fingerprints used at build time. Compatible selection still checks
the source, recipe, dependency payloads, compiler profile and target ABI.
Changing any of these inputs or requesting an exact build refreshes the
checker when the required artifact is absent.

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
archives from the cache with the matching SDK runtime.

They need no source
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
The image builder also registers the native system packages. It checks the
full recovery inventory before publishing the image.

| Package | Contents and update path |
| --- | --- |
| `tunix-core` | The kernel and boot image, init, libc and its loader, signed core services and the embedded recovery payload form one build-matched release. The disk inventory protects its copies and generated base files. Update through coordinated boot-image tooling. |
| `tunix-drivers-base` | Independently updatable bundled drivers and their detached endorsement records. |
| `tunix-tools` | Installable native commands such as `ip`, `ifup`, `dmesg`, `ps`, `lsblk`, `mount`, `reboot` and the account administration clients. They require the system API release and can be updated with tpkg. |
| `tunix-base` | The metapackage that selects core, bundled drivers and tools, plus `e2fsprogs` and `dosfstools` in the standard demo. |

The embedded boot checkers are static recovery builds from `e2fsprogs` and
`dosfstools`. The installed administrator-facing `e2fsck` and `fsck.fat`
belong to those ports. Updates to their recovery variants follow the core
release.

`make demo ROOT_SYSTEM_PACKAGES="$PWD/build/system-packages"` also exports
the tools, bundled driver and metapackage archives. Install a compatible
`tunix-tools` archive through the signed repository or with
`tpkg add --replace /path/to/tunix-tools-VERSION.tpkg`. Compatible driver archives use the same replacement command. On older
images where the bundled package is held, run `tpkg unhold tunix-drivers-base`
after updating core. The boot image delivers core.

On an installed image whose protected `tunix-base` still owns files, run
`tpkg migrate-base SEED` using the registration seed from a matching
reference image. The native manager checks the old inventory and on-disk
system files before transferring ownership in one database transaction.
Local configuration, port packages and their installation reasons remain in
place.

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
intent and staging links make replay idempotent.

Package database updates
commit after the filesystem edits are synchronized. Publication and replay
retain up to eight distinct parent directory descriptors at a time. Siblings
share a directory fence, including replay of an already published name.
Creating a directory also retains its parent. A full batch is synchronized
before reuse and the last batch finishes before intent retirement.

Query commands can read
the last committed package inventory while a writer works. After an abrupt
machine stop, run the normal offline ext2 check before mounting the disk, then
run `tpkg repair`. Mutating commands also replay a pending intent before
beginning new work.

Each replacement is atomic at its pathname. A group of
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
Optional `provides`, `conflicts`, `breaks`, `replaces`, `replaces_files` and
`config_files` are arrays.
Existing plain runtime dependency names work without a recipe change.

`replaces` selects a whole-package successor. The replacement inherits the
old package's manual-install status. A held package stays installed until
the administrator releases the hold. For a split that keeps the old package
name, the new library output declares `breaks` and `replaces_files` with a
bound such as `bzip2<0:1.0.8-1`. The donor must be upgraded in the same
transaction, the upgraded payload must omit the moved paths, and the bound
must match the old installed version. The new owner is written with the same
transaction intent as the file replacement. Keep configuration files with
their existing owner when splitting a package. On a live upgrade, select the
new development packages explicitly to retain link files that previously
came bundled with a runtime package.

Each operation uses the explicitly chosen repository. Multi-repository policy,
persistent catalog caching and live generated-file triggers are future
extensions. The image builder regenerates the Info index during assembly.

## Userspace driver packages

`tunix-core` is the system release unit. The kernel boot image, signed core
`-srv` services, and their mutual interfaces share one build identity and ship
together. The base inventory also owns init, the runtime and other base system
files on the ext2 root. Disk-installed drivers have separate package owners:

| Package | Payload |
| --- | --- |
| `tunix-drivers-base` | Drivers shipped with the default system build, initially `e1000e-drv`, `virtio-net-drv`, `rtl8169-drv`, `virtio-gpu-drv`, and `edu-drv` in profiles that include it |
| `tunix-drivers-gpu` | A future optional set of advanced GPU drivers |
| `btmtk-drivers` | Example of a separate package for a hardware family, maintained by Tunix or a third party |

Executable names still end in `-drv` and install under
`/usr/libexec/drivers`. Group packages according to how drivers are built
and updated. Keep embedded boot and recovery copies in the boot image so
they can start before the ext2 root is available.

Build the bundled packages alongside the system by default. Give each driver
package its own version and build identity so it can ship a fix against a
published `tunix-core` SDK. The driver contract consists of the published
kernel and service interfaces that the driver uses.

Initially require an exact match to the system's driver API release and to
the revisions of each kernel or service protocol the driver uses. Keep the
driver API release independent of the Git commit in the system build string.
For example, a Realtek fix can publish `tunix-drivers-base 0.0.1-2` targeting
driver API `0.0.1` and the same NIC transport revision.

A package targeting
API `0.0.2` requires a base that advertises `0.0.2`. Publish this contract
from the system build for both the SDK and the image inventory. Tpkg checks
the installed system's contract before committing. The launch path separately
checks the running kernel's and services' revisions before granting access.

Independent updates require authenticated admission of drivers loaded from disk.
Keep the embedded signer and build-identity checks for the embedded images.
For a disk driver, authenticate the exact executable from immutable backing
against an approved driver signing policy and the declared ABI requirements.
The kernel still authorizes devices, MMIO, DMA and IRQs under its device and
IOMMU policy. Package signatures authenticate the distribution artifact.

Fresh images register the bundled drivers as an independently updatable package.
The controlled PCI driver launch prefers an endorsed disk copy when its record is present. An installed update takes effect
on reboot or after the driver supervisor has quiesced the old owner and retired
its grants. Preserve the embedded recovery driver for early boot and recovery.

Qualify a driver-only bugfix on the original running system release. Check
that the boot image and core services retain their original hashes, reject
older and newer incompatible driver contracts in both installation and launch,
and exercise ownership migration and the embedded fallback. Reuse the virtual
NIC and virtio GPU tests for selection, launch and device retirement.

## Native libraries

Binary packages follow Debian names for the outputs Tunix builds. The older
mixed packages had one owner for the command, runtime libraries and link
files, where present. The demo installs the applicable command, runtime and
development outputs below.

| Source port | Command or data | Shared runtime | Development |
| --- | --- | --- | --- |
| zlib | | `zlib1g` | `zlib1g-dev` |
| libpng | | `libpng16-16t64` | `libpng-dev` |
| FreeType | | `libfreetype6` | `libfreetype-dev` |
| bzip2 | `bzip2` | `libbz2-1.0` | `libbz2-dev` |
| xz | `xz-utils` | `liblzma5` | `liblzma-dev` |
| openssl | `openssl` | `libssl3t64`, `openssl-provider-legacy` | `libssl-dev` |
| curl | `curl` | `libcurl4t64` | `libcurl4-openssl-dev` |
| ncurses (narrow and wide) | `ncurses-base` | `libncurses6`, `libncursesw6`, `libtinfo6` | `libncurses-dev` |
| readline | `readline-common` | `libreadline8t64` | `libreadline-dev` |
| libgcc, libstdcxx | | `libgcc-s1`, `libstdc++6` | `libgcc-15-dev`, `libstdc++-15-dev` |
| libtool | `libtool` | `libltdl7` | `libltdl-dev` |
| libm | | `libm` | `libm-dev` |
| bison, flex | `bison`, `flex` | | `libbison-dev`, `libfl-dev` |
| util-linux | `util-linux` | | `libblkid-dev`, `libfdisk-dev`, `libsmartcols-dev`, `uuid-dev` |
| gmp, mpfr, mpc | | | `libgmp-dev`, `libmpfr-dev`, `libmpc-dev` |
| libarchive, libsolv, libxcrypt | | | `libarchive-dev`, `libsolv-dev`, `libcrypt-dev` |
| sqlite | `sqlite3` | | `libsqlite3-dev` |

The wide ncurses runtime also carries Tunix's existing `libtinfow` ABI. The
`zstd` package ships the static archive and headers as one default install.
The SQLite development package ships the static archive, headers and
pkg-config metadata. SQLite provides rollback and WAL modes with pthread
serialization and filesystem synchronization. Other applications choose
their own journal mode. Install `sqlite3-dbgsym` separately for symbols that
match the exact CLI build.
Loadable extensions and SQL math functions are outside this profile.

Libarchive reads the pax tar and zstd streams produced by the host packer.
The demo explicitly selects the single `zstd` package. Its recipe builds
upstream's `libzstd.a` target and installs the archive and its public headers
for native compression and decompression. Libsolv supplies the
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

### Building and endorsing a userspace driver

`make -j32 driver-sdk-package` writes `tunix-driver-dev` under
`$(BUILD_DIR)/driver-packages/`. Install it with `tpkg add` alongside the
native compiler and Make. It depends on `tunix-devel` for the common headers,
startup object and static libc. Cross builds get the same driver files from
`make sdk` under `sysroot/usr/share/tunix/driver-sdk`.

For a local PCI NIC driver, a minimal Makefile is:

```make
DRIVER = example-drv
DRIVER_CLASS = nic
DRIVER_OBJECTS = main.o
include /usr/share/tunix/driver-sdk/driver.mk
```

Build as the ordinary developer and strip before signing. Keep the key
directory outside the package staging tree. The following commands produce
a detached record covering the exact ELF, identity, class and PCI match list:

```sh
make CC=gcc
strip example-drv
driverctl keygen local-signer
driverctl sign local-signer/private.pem example-drv example-drv nic 10ec:8168 example-drv.record
driverctl verify local-signer/public.pem example-drv example-drv nic 10ec:8168 example-drv.record
```

Install the executable and its detached endorsement together as
`/usr/libexec/drivers/NAME-drv` and `NAME-drv.record`.

| Administrator operation | Result |
| --- | --- |
| `driverctl enroll local-signer/public.pem nic` | Enroll the public key for the NIC class. Root-owned `/etc/tunix/driver-keys/nic/` indexes it by the SHA-256 digest of its DER encoding. |
| `driverctl select 8086:10d3 NAME-drv` | Select the disk executable for matching PCI vendor/device IDs at the next controlled launch. |
| `driverctl selected 8086:10d3` | Report the configured choice. |
| `driverctl select 8086:10d3 embedded` | Request the boot copy. |
| `driverctl select 8086:10d3 default` | Clear the override. A missing default record permits embedded fallback. |

Selection changes require root. A broken record or an unavailable explicitly
selected driver fails admission. Revoking a key affects subsequent launches;
retire the current owner to stop an already running driver.

The ELF contains a retained Tunix note naming its target, system API release,
driver class, and versioned interfaces. The kernel checks the same descriptor
on embedded driver authentication. Maintain the reviewed fingerprints and
semantic revisions in `data/driver-sdk/interfaces.json`. The generator hashes
the interface declarations and protocol definitions conservatively.

A change
to a private implementation outside those definitions needs no new contract.
Changes in ownership, ordering or lifetime require a revision even when every
field retains its previous layout. Set `DRIVER_PROFILE` to `e1000e`, `virtio-net`, or `rtl8169` when building against the corresponding provider. Each bundled NIC ELF declares the common transport and its provider-specific contract.

The driver signing key is independent of the embedded service build key.
Development builds generate one persistent key per build directory. For a
release, set `DRIVER_RELEASE_PUBLIC_KEY` to an Ed25519 public PEM when building
the core. Only `make driver-sign` needs the matching `DRIVER_SIGN_KEY` private
PEM. It emits the bundled detached records in `$(BUILD_DIR)/driver-signing/`.
A signed PCI ID identifies a candidate for the existing kernel provider checks.

The v1 detached record begins with five LF-terminated ASCII lines. In order
these are `TUNIX-DRIVER-1`, the executable identity, its class, its comma-separated
lowercase PCI vendor/device matches, and the 128 lowercase hex digits of the
ELF SHA-512 digest. Ed25519 signs those five lines including the final LF.
The record appends the signer's 44-byte Ed25519 SubjectPublicKeyInfo DER and the
64-byte signature. The public key identifies the signer for lookup in a trusted
key set. Supplying a key with a record confers no trust. The signed ELF digest
also covers the linked contract note.

`make -j32 test-driver-contract` exercises the core contract reader on all
bundled drivers. `make -j32 test-driver-sdk DRIVER_TEST_ROOT=build/demo` uses
a populated demo toolchain tree and a disposable KVM root. It installs the
SDK package, compiles and strips a driver with native GCC, enrolls a local
key, signs and verifies the executable, tests tampering and powers off.
