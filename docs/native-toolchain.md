# Native C and C++ toolchains {#native_toolchain_plan}

The native GNU development environment supplies GCC/G++ 15.2.0, binutils 2.46
and Make 4.4.1 for `x86_64-unknown-tunix`. An ordinary user can generate a
build system, compile, link, run tests and stage an installation on a writable
filesystem. The toolchain builds itself inside Tunix. Boot image construction still
uses host tools, including GRUB and the service signer.

The [Rust toolchain](rust.md) uses the same target GCC driver, startup files and unwinder.

## Clang and LLVM

The LLVM 23.1.8 port targets `x86_64-unknown-tunix` in both the Linux-hosted
cross driver and native compiler. `clang` and `clang++` use Tunix headers,
GCC's runtime and libstdc++, LLD, the native dynamic loader and PIE. The
target selects x86-64-v3 with the additional [Tunix CPU features](x86-execution.md)
and emits CET shadow-stack metadata. GCC remains the default system compiler.

| Task | Command |
| --- | --- |
| Compile in Tunix | `clang -O2 hello.c -o hello` or `clang++ -O2 -pthread app.cc -o app` |
| Inspect native tools | `clang -dumpmachine`, `llvm-config-23 --host-target`, `ld.lld -v` |
| Build cross tools on Linux | `make -j32 llvm-cross` |
| Produce the native packages | `make -j32 llvm` |
| Run the native compiler in a VM | `make -j32 test-llvm` or `make -j32 test-llvm-uefi` |

The demo includes the `clang`, `llvm` and `lld` selectors, versioned binaries,
`llvm-23-dev` and `libclang-23-dev`. Use `llvm-config-23` for the LLVM and
Clang C APIs. The unversioned `llvm-config` belongs to Rust's LLVM 21 SDK.
Keep LLVM bitcode and the tool that consumes it on the same release.
Native object files provide the interchange format between compiler families.

A source build needs Clang 22 on Linux, CMake, Ninja and the GNU target
toolchain. The port prepares a versioned host-tool directory under
`LLVM_DIR` (default `build/llvm`). Host TableGen programs generate the
target tables. A matching binary package skips LLVM source extraction and
host compilation. The VM fixture covers TLS, C++ thread exceptions, static
archives, ThinLTO, virtual-call CFI, CET notes and the LLVM/Clang C APIs.

## Build, host and target

The existing wrapper SDK exports the public headers, CRT, loader and libc.
The GNU cross compiler and its target-built C++ runtime use those interfaces.
Each configuration below has its own object directory and tool search paths.

Since `libstdc++6` revision `0:15.2.0-2`, `std::chrono::steady_clock` uses
`CLOCK_MONOTONIC`. This lets a C++ deadline pass directly to a native
[timed wait](pthread-runtime.md#private-wait-words) without a clock conversion.
The package build checks the runtime configuration before accepting an
existing compiler product. The [Qt test](qt6.md) checks both clock epochs
and a real timed wait in the guest.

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

#### Installing or reusing native packages

The development and maintainer package locks live under `build/gnu-development`.
Use lock replay to stage existing binaries. The multi-hour self-hosted GCC
build runs only on an explicit `make test-gnu-bootstrap`. Normal builds,
`make demo` and the general test suite skip it.

Plain `make demo` includes the packaged GCC/G++, binutils, Make and development
files. Staging prefers compatible cached packages. On a new host without compiler
packages or prepared compiler products, run `make gnu-packages` once to produce
the seed. The demo also includes the native maintainer tools.

`make ports-plan PORT=gcc` checks the installed demo SDK and package cache.
The seed's source fingerprint covers the compiler patches, product tools and
`mk/gnu-cross.mk`. Test orchestration in `mk/ports.mk` can change independently.
The cache recognizes the original fingerprint for the identical extracted
seed rules. An SDK change can refresh `tunix-devel` without rebuilding GCC
or a saved guest-built Perl. Explicit exact builds still check full input
provenance.

The persistent bootstrap
fixture refuses to replace a previous build disk. Use `GNU_BOOTSTRAP_DIR`
to retain separate runs.

Native build guests default to 24 vCPUs on the 9950X,
and use the available CPU count on smaller hosts. Perl, Libtool and the compiler
bootstrap use a matching job count. The explicit two-token Make jobserver test
still exercises token exhaustion and recovery. Set `GNU_BOOTSTRAP_JOBS`, `GNU_BOOTSTRAP_MEMORY_MIB`
and `GNU_BOOTSTRAP_DISK_MIB` for the build guest.

The host's Make jobserver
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

#### Native GCC bootstrap findings

GCC's x86 scheduling-table generator uses a heap worklist for its depth-first
state traversal. The upstream recursive walk exhausted Tunix's original 64 KiB user CET
shadow stack, even though its ordinary stack still had space. With the same
machine description, the iterative Tunix generator and the original Linux-hosted
generator produced byte-identical `insn-automata.cc` (SHA-256
`21d6d5f64b01f8aed5aadda1b1f608ad36cb1c37f210846ebc93450e004b6984`).

User shadow stacks now support [accounted demand growth](userspace.md).
The first-stage GCC and G++ passed their internal self-tests after libc gained
nested stream pushback.

Compiling libstdc++'s `tzdb.cc` then reached the same
guard in the compiler's garbage collector (`ggc_set_mark`). The page fault had
its shadow-stack-access bit set, and the fault address was eight bytes below
the first usable shadow page. The guarded demand-growth tests cover 10,000
nested calls, signal delivery on an unbacked leaf, fork accounting and
resource-limit refusal in KVM. With SHSTK active, the native first-stage
compiler subsequently built `tzdb.o` and the archiver incorporated it in
libstdc++'s C++20 archive.

GNU tar's extraction of the generated header archive also exercises VFS
`mkdirat` semantics for an existing `.` entry.

#### Compiler test coverage

The host-driven DejaGnu board lives in `tests/toolchain/dejagnu`. Set
`DEJAGNU` to its absolute `site.exp`, select `--target_board=tunix` and set
`TUNIX_DG_RUNNER` to the absolute `tools/toolchain_guest_run.py` for execution
tests. Use both a C executable and a C++ exception test to cover guest execution.
The separate C++ DSO fixture exercises the dynamic loader and unwinder.

## Toolchain contracts

| Component | Tunix contract | Qualification |
| --- | --- | --- |
| Process launch (8.1) | Disk exec leases compiler images through the page cache. | `test-sdk` exercises large images and argv, interpreter chains, ordered spawn actions and inherited stack limits. See [disk exec](disk-exec.md). |
| GNU target (8.2) | BFD, GAS and ld.bfd target native x86-64 ELF. GCC selects Tunix startup, PIC, eager binding, SysV hash, stack probes and SHSTK. Dynamic exec uses `/lib/ld-tunix.so`. Static PIE has its own relocation startup. | Test IFUNC in C programs and compare a GNU ed release build with the [wrapper SDK](ports.md). |
| Hosted C++ (8.3) | libstdc++ uses native pthreads and unversioned symbols, disables GNU-unique emission and shares the libgcc unwinder. | Test TLS destruction, containers, files, atomics, RTTI, singleton identity and an exception crossing a dynamically loaded DSO. See [runtime loading](runtime-loader.md). |
| Package layout (8.4) | Drivers and binutils in `/usr/bin`, private executables in `/usr/libexec/gcc`, target support in `/usr/lib/gcc`, public headers in `/usr/include` and shared runtimes in `/usr/lib`. GCC uses GMP, MPFR and MPC. | Recursive Make supports FIFO and inherited-pipe [jobservers](https://www.gnu.org/software/make/manual/html_node/POSIX-Jobserver.html). |
| Maintainer tools (8.5) | Bash, GNU awk, M4, patch, pkgconf, Perl, Autoconf, Automake, Libtool, Bison, flex and Texinfo handle configure and regeneration. | Pinned bootstrap releases use private Autoconf 2.69 and Automake 1.15.1. |
| LTO and delivery (8.6) | The host frontend builds and locks packages. Tunix installs through [tpkg](tpkg.md) and rebuilds with an offline manifest and shell driver. | The archive test requires the matching linker plugin to consume GCC IR. |
| Bootstrap (8.7) | `bootstrap-lean` builds stage one with the seed, stage two with stage one and compares stages two and three. The ext2 build tree survives clean shutdown. | The final fixture installs the rebuilt ed payload in a fresh guest, checks ownership and reads back an edit. See [GNU native bootstrap](https://gcc.gnu.org/install/build.html). |

The supported compiler languages are C and C++ for a single 64-bit Tunix ABI.
Multilib, Graphite/ISL, sanitizers and GDB remain outside the qualified set.

## Build-limit audit

| Interface | Finding and disposition |
| --- | --- |
| Executable size and image quotas | Disk exec and DSO loading use leased inode metadata and the normal page cache. The existing budgets for full-file copies protect real kernel allocations. |
| ELF geometry and metadata | The host GCC 15.2 `cc1plus` has a 1.61 MiB dynamic string table. Dynamic symbols, strings and relocations are now bounded by readable mapped segments. PIE and DSO extents use available user VA. Static PIE checks each relocation table against file-initialized segment bytes. The SDK fixture executes a static PIE with 44,000 relative relocations and IFUNC startup. |
| Process launch | Exec uses a stack-derived argument budget, with 2 MiB at the default stack size. Spawn grows beyond its 32 inline actions. Existing file descriptor inheritance and CLOEXEC rules apply. |
| Vectored I/O | The native limit was 16. File and socket operations now accept 1024 entries. Small lists stay inline. FreeBSD also publishes IOV_MAX=1024. |
| Descriptors | Sparse allocation grows under `fs.nr_open` (default 1,048,576). See [process limits](process-limits.md) for soft and hard defaults and admission rules. Use poll or persistent readiness for high descriptors. |
| Pipes and processes | A 12-job native build exhausted the former 16-object budget in concurrent shell substitutions. Pipes and live FIFOs have a per-UID page reservation with a 16-page default per pipe, on-demand payload backing and atomic 4 KiB writes. Make's pipe jobserver exchanges single-byte tokens. Default scheduler builds admit 1024 processes and 4096 threads system-wide. |
| Build shell | The packaged Bash supports temporary files on ext2 and handles a 12,000-byte here-document in the native guest. |
| Paths, dependencies and packaging | Loader basenames and explicit absolute plugin paths use the native limits of 255 and 4095 bytes. Program headers use the 64 KiB executable-loader limit. Startup metadata grows with the actual dependency graph, and TLS follows validated segment sizes and alignment. The package validator accepts native ET_DYN binaries and nonexecutable x86-64 ET_REL objects under /usr/lib with validated section-table bounds. |

Linux distinguishes its per-process FD resource limit from the system ceiling.
[Linux filesystem limits](https://docs.kernel.org/admin-guide/sysctl/fs.html) and
[FreeBSD public limits](https://github.com/freebsd/freebsd-src/blob/main/sys/sys/syslimits.h).
