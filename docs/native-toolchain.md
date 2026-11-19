# Native GNU C and C++ toolchain {#native_toolchain_plan}

The native GNU development environment supplies GCC/G++ 15.2.0, binutils 2.46
and Make 4.4.1 for `x86_64-unknown-tunix`. An ordinary user can generate a
build system, compile, link, run tests and stage an installation on writable
ext2. The toolchain builds itself inside Tunix. Boot image construction still
uses host tools, including GRUB and the service signer.

## Build, host and target

The existing wrapper SDK exports the public headers, CRT, loader and libc.
The GNU cross compiler and its target-built C++ runtime use those interfaces.
Each configuration below has its own object directory and tool search paths.

| Product | Build runs on | Compiler runs on | Generates code for |
| --- | --- | --- | --- |
| Cross development kit | Linux | Linux | Tunix |
| Installable native seed | Linux | Tunix | Tunix |
| Self-host rebuild | Tunix | Tunix | Tunix |

In the middle row, generators that execute during the build still need Linux
compilers. Programs destined for the guest use the first row's cross compiler.
Libraries such as GMP must match the machine running the resulting compiler.
Both systems are x86-64, so inspecting the machine field alone cannot detect a
Linux dependency. Check predefined macros, include and library searches, ELF
interpreter, dependencies and execution in a guest. [GCC build, host and target conventions](https://gcc.gnu.org/install/configure.html)

## Building the native seed

Run `make -j32 gnu-packages` on the 9950X to build the Linux-hosted cross tools,
Tunix-hosted GCC and binutils, target libraries, and opt-in development packages.
`gnu-cross` builds the cross compiler and target runtimes. Both configurations
target `x86_64-unknown-tunix`. Bootstrap helpers run on the build host. The seed
uses target GMP, MPFR and MPC archives. The cross compiler uses host-built
prerequisites.

The native seed has compiled C and C++20 as UID 1000 on a writable BIOS guest.
GNU Make launched parallel compilations. The program linked an IR-only archive
through gcc-ar, gcc-ranlib, gcc-nm and the linker plugin, then ran successfully.
A separate guest fixture runs binaries from the cross compiler and checks static
and dynamic PIE, constructors, TLS destructors and exception propagation from
a dynamically loaded C++ library.

Both FIFO and inherited-pipe Make jobservers passed a recursive interruption
test on Tunix. The 4.4.1 port returns a terminated recipe's borrowed token
before closing the jobserver. The unpatched release lost that token on Tunix
and Linux. The guest also passed the stack-protector exit test and an editing
script using the same GNU ed release built by both compilers on BIOS and UEFI.

Perl 5.42.0 uses eager loads of explicit XS module paths. The port omits
Sys::Syslog because Tunix has no syslog endpoint. Its native build and staged
install took 656 seconds in the 24-vCPU guest with 1.11 GiB sampled peak
process-group RSS. An earlier two-vCPU run took 704 seconds and 450 MiB.
Native Libtool 2.5.4 records the installed Tunix compiler and search
paths. Building its installed script on Linux captured host compiler paths.

The locked maintainer image ran `autoreconf -fi` as UID 1000, built a shared
library and executable, ran `make check`, and executed the staged program
against its installed library under `DESTDIR`. It also built and ran a parser
from Bison and Flex inputs and generated an Info manual with Texinfo.
Guest timings include filesystem work.

### Qualification commands

| Command | Result to inspect |
| --- | --- |
| `make -j32 test-gnu-target` | Cross-built ELF, C++ DSO and C/SDK editor comparisons on a disposable disk |
| `make -j32 test-gnu-seed` | UID 1000 builds and runs a mixed C/C++ program, with an IR-only archive and recursive GNU Make |
| `make -j32 gnu-perl` | A Tunix guest configures and builds Perl and installs it into an unprivileged staging directory |
| `make -j32 test-gnu-maintainers` | The native maintainer package set generates, builds, tests and stages an Autotools project |
| `make -j32 test-gnu-package-install` | Live signed installation, package upgrade, ownership checks and an unprivileged compile |
| `make -j32 test-gnu-bootstrap` | A clean persistent disk, source manifest, native bootstrap comparison and subsequent port rebuild |

The development and maintainer package locks live under `build/gnu-development`.
Use lock replay to stage existing binaries. The multi-hour self-hosted GCC
build runs only on an explicit `make test-gnu-bootstrap`. Normal builds,
`make demo` and the general test suite skip it.
Plain `make demo` includes the packaged GCC/G++, binutils, Make and development
files. Staging prefers compatible cached packages. On a new host without compiler
packages or prepared compiler products, run `make gnu-packages` once to produce
the seed. The full maintainer package set is opt-in. The persistent bootstrap
fixture refuses to replace a previous build disk. Use `GNU_BOOTSTRAP_DIR`
to retain separate runs. Native build guests default to 24 vCPUs on the 9950X,
and use the available CPU count on smaller hosts. Perl, Libtool and the compiler
bootstrap use a matching job count. The explicit two-token Make jobserver test
still exercises token exhaustion and recovery. Set `GNU_BOOTSTRAP_JOBS`, `GNU_BOOTSTRAP_MEMORY_MIB`
and `GNU_BOOTSTRAP_DISK_MIB` for the build guest. The host's Make jobserver
controls host jobs independently. The serial log includes compiler diagnostics,
wall time and sampled process-group memory and filesystem use. A 250 ms sample
can miss short peaks and summed process RSS counts shared pages in each process.

The live package test installed GCC and Make from a signed local repository,
upgraded Make, checked package ownership of the compiler and CRT, and used
the installed toolchain as an ordinary user to link and run the IR-only archive.
The same native compilation and recursive jobserver checks passed on a guest
with full kernel and userspace LTO. Construct its package lock with the SDK
exported by that build; the assembled root owns the matching interpreter and
libc. Coreutils links its long-double helpers from libm even when LTO folds
the corresponding configure probes to constants.

GCC's x86 scheduling-table generator uses a heap worklist for its depth-first
state traversal. The upstream recursive walk exhausted Tunix's original 64 KiB user CET
shadow stack, even though its ordinary stack still had space. With the same
machine description, the iterative Tunix generator and the original Linux-hosted
generator produced byte-identical `insn-automata.cc` (SHA-256
`21d6d5f64b01f8aed5aadda1b1f608ad36cb1c37f210846ebc93450e004b6984`).
User shadow stacks now support [accounted demand growth](userspace.md).
The first-stage GCC and G++ passed their internal self-tests after libc gained
nested stream pushback. Compiling libstdc++'s `tzdb.cc` then reached the same
guard in the compiler's garbage collector (`ggc_set_mark`). The page fault had
its shadow-stack-access bit set, and the fault address was eight bytes below
the first usable shadow page. The guarded demand-growth tests cover 10,000
nested calls, signal delivery on an unbacked leaf, fork accounting and
resource-limit refusal in KVM. With SHSTK active, the native first-stage
compiler subsequently built `tzdb.o` and the archiver incorporated it in
libstdc++'s C++20 archive. GCC subsequently completed its upstream comparison
of stage two and stage three on the persistent build disk with 24 guest CPUs.
The resulting compiler rebuilt Make, Autoconf, Automake, Libtool and GNU ed.
Ed passed its upstream tests. A fresh guest installed `rebuilt-ed.tpkg` and
used the installed editor to write and read back a file.

The resumed native builds accumulated about 6 h 11 min across changes to the
guest and toolchain. The initial configuration had 12 vCPUs and 16 GiB RAM,
and the final configuration had 24 vCPUs and 32 GiB RAM. Sampled peaks were
7.94 GiB summed build-process RSS and 7.93 GiB filesystem use. Use a fresh
single-configuration run for timing comparisons.

GNU tar's extraction of the generated header archive also exercises VFS
`mkdirat` semantics for an existing `.` entry.

The host-driven DejaGnu board lives in `tests/toolchain/dejagnu`. Set
`DEJAGNU` to its absolute `site.exp`, select `--target_board=tunix` and set
`TUNIX_DG_RUNNER` to the absolute `tools/toolchain_guest_run.py` for execution
tests. On the 9950X, selected cross-tool suites recorded 807 GAS passes (4
unsupported), 124 linker-script passes (1 expected failure, 16 unsupported),
31 GCC diagnostic passes, 341 G++ diagnostic passes (3 expected failures),
and one libstdc++ type-trait compilation pass. These counts cover the selected
tests only. The same board ran GCC's `gcc.dg/c99-bool-1.c` in a Tunix guest,
and G++'s `g++.dg/eh/ehopt1.C` passed execution under C++98, C++11 and C++17.
The separate C++ DSO fixture exercises the dynamic loader and unwinder.

## Toolchain contracts

- **8.1. Process launch.** Disk exec leases the compiler image through the page
  cache. `test-sdk` covers large images and argument vectors, interpreter chains,
  ordered spawn actions and inherited stack limits. [Disk exec](disk-exec.md)
- **8.2. GNU target.** BFD, GAS and ld.bfd use the native x86-64 ELF ABI. The
  GCC specs select Tunix startup files, PIC, eager binding, SysV hash, stack
  probing and SHSTK. Dynamic executables name `/lib/ld-tunix.so`; static PIE
  uses its own relocation startup. The C qualification covers IFUNC and
  compares a released GNU ed build against the wrapper SDK. [SDK](ports.md)
- **8.3. Hosted C++.** libstdc++ uses native pthreads, unversioned symbols and
  no GNU-unique emission. Normal C++ links share the libgcc unwinder. The
  guest tests thread-local destruction, containers, filesystem access,
  atomics, RTTI and singleton identity, and catches an exception thrown from
  a dynamically loaded DSO before closing it. [Runtime loader](runtime-loader.md)
- **8.4. Native packages.** Compiler drivers and binutils install in `/usr/bin`.
  Compiler-private executables live under `/usr/libexec/gcc`, target support
  files under `/usr/lib/gcc`, public headers under `/usr/include` and shared
  runtimes under `/usr/lib`. GMP, MPFR and MPC supply GCC's arithmetic
  prerequisites. Recursive Make supports both FIFO and inherited-pipe
  jobservers. [GNU Make jobserver](https://www.gnu.org/software/make/manual/html_node/POSIX-Jobserver.html)
- **8.5. Maintainer tools.** Bash, GNU awk, M4, patch, pkgconf, Perl,
  Autoconf, Automake, Libtool, Bison, flex and Texinfo support native
  configure and regeneration. The bootstrap keeps Autoconf 2.69 and Automake
  1.15.1 in a private prefix for the pinned toolchain releases.
- **8.6. LTO and delivery.** The archive test requires the linker to consume
  GCC IR using the matching plugin. The Linux ports frontend builds and
  locks the optional development packages. Tunix installs them through
  ordinary `tpkg` transactions. The native rebuild uses an offline source
  manifest and shell driver. [Package management](tpkg.md)
- **8.7. Bootstrap.** `bootstrap-lean` uses the native seed to build stage one,
  uses stage one to build stage two, and compares its output with stage three.
  The persistent ext2 build disk retains the build tree across clean shutdown.
  The final package fixture copies the rebuilt ed payload to a fresh guest,
  checks ownership and exercises an edit, write and readback.
  [GNU native bootstrap](https://gcc.gnu.org/install/build.html)

The supported compiler languages are C and C++ for a single 64-bit Tunix ABI.
Multilib, Graphite/ISL, sanitizers and GDB remain outside the qualified set.

## Build-limit audit

| Interface | Finding and disposition |
| --- | --- |
| Executable size and image quotas | Disk exec and DSO loading use leased inode metadata and the normal page cache. The existing budgets for full-file copies protect real kernel allocations. |
| ELF geometry and metadata | The host GCC 15.2 `cc1plus` has a 1.61 MiB dynamic string table. Dynamic symbols, strings and relocations are now bounded by readable mapped segments. PIE and DSO extents use available user VA. Static PIE checks each relocation table against file-initialized segment bytes. The SDK fixture executes a static PIE with 44,000 relative relocations and IFUNC startup. |
| Process launch | Exec, libc's variadic wrappers and shell fallback accept the 512 KiB aggregate budget. Spawn grows beyond its 32 inline actions. Existing file descriptor inheritance and CLOEXEC rules apply. |
| Vectored I/O | The native limit was 16. File and socket operations now accept 1024 entries. Small lists stay inline. FreeBSD also publishes IOV_MAX=1024. |
| Descriptors | Segmented allocation supports 1024 slots per process. Linux exposes a configurable hard ceiling and RLIMIT_NOFILE. Tunix still needs a per-process soft/hard limit and a larger sparse ceiling if builds hit EMFILE. A ceiling increase must account for libc dispatch arrays, select's fd_set ABI and descriptor transfer. |
| Pipes and processes | A 12-job native build exhausted the former 16-object budget in concurrent shell substitutions. Pipes and live FIFOs now have their own budget of 1024 buffers per real UID and 4096 system-wide. A pipe buffers 16 KiB and supports atomic 4 KiB writes. Make's pipe jobserver exchanges single-byte tokens. Default scheduler builds admit 1024 processes and 4096 threads system-wide. |
| Build shell | The packaged Bash supports temporary files on ext2 and handles a 12,000-byte here-document in the native guest. |
| Paths, dependencies and packaging | Loader basenames and explicit absolute plugin paths now use the native component and path limits of 255 and 4095 bytes. The loader allows 32 program headers, 16 startup objects and 64 KiB per TLS template. The Linux host's cc1plus has 15 program headers and nine direct dependencies. Measure the entire Tunix dependency graph, including transitive libraries. The package validator accepts native ET_DYN binaries and nonexecutable x86-64 ET_REL objects under /usr/lib with validated section-table bounds. |

Linux distinguishes its per-process FD resource limit from the system ceiling.
[Linux filesystem limits](https://docs.kernel.org/admin-guide/sysctl/fs.html) and
[FreeBSD public limits](https://github.com/freebsd/freebsd-src/blob/main/sys/sys/syslimits.h).
