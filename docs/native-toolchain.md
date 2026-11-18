# Wave 8 proposal: self-hosting GNU C and C++ {#native_toolchain_plan}

Wave 8 should let an ordinary user install a development environment, generate
a build system, compile and test a package, and rebuild GCC itself on Tunix.
The final demonstration is a clean ext2 guest building GCC through its native
three-stage bootstrap and using the resulting compiler to build another port.
Building a bootable Tunix distribution from inside Tunix is a separate milestone
with extra dependencies such as the image builder, GRUB and signing tools.

## Starting point

The [SDK](ports.md) uses Python wrappers around Linux-hosted GCC and binutils.
It already defines the target name, exports the public headers, CRT and libc,
and produces Tunix PIEs and DSOs. It permits compiler-owned arithmetic helpers.
A native toolchain needs its own target specs, target-built libgcc and a hosted
C++ runtime. The development host checked for this plan uses GCC 15.2.0,
binutils 2.46 and Make 4.4.1. Use those upstream releases as the initial
comparison point, then pin archive checksums and recipe revisions. Prefer
release archives with reviewed patches. GCC and binutils are good candidates
for maintained Tunix forks if their target ports grow across release updates.

Build and package three configurations separately. Each gets its own object
directory, tool search paths, dependency prefix and cache identity.

| Product | Build runs on | Compiler runs on (host) | Generates code for (target) |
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

## Milestones and acceptance

1. **Build-process foundations.** The exec and loader changes are implemented.
   `test-sdk` exercises large leased files, an interpreter chain, a large
   environment, ordered spawn file actions and a small inherited stack.
   See the [exec contract](disk-exec.md) and the audit below. During compiler
   bring-up repeat on actual compiler binaries and collect peak usage under
   recursive Make.

2. **Make Tunix a binutils and GCC target.** Teach GNU config, BFD, GAS and
   ld.bfd about `x86_64-unknown-tunix`, reusing x86-64 ELF and relocations.
   Add GCC target selection, OS builtins, driver specs, start/end files and
   target library selection. Build a Linux-hosted C/C++ cross compiler,
   install the Tunix SDK headers/CRT/libc into its sysroot, then build target
   runtime libraries. Bring up C links first. Verify dynamic PIE, static PIE,
   shared objects and relocatable links, including `/lib/ld-tunix.so`, PIC,
   eager binding, SysV hash, stack probing, CET and the Tunix ISA baseline.
   Check IFUNC and an optional-ISA routine selected at runtime. Run an existing
   C port with both SDKs before moving existing recipes to the new compiler.
   [GNU binutils](https://www.gnu.org/software/binutils/) and [Tunix SDK link contract](ports.md)

3. **Qualify hosted C++.** Port libgcc, the shared unwinder, libsupc++ and
   libstdc++. Use native pthreads for GCC's thread primitives. Complete the
   public C/C++ header and math interfaces the libraries actually exercise,
   including `-lm` linkage and required float/long-double operations. Decide
   the Tunix C++ ABI defaults before distributing dependent packages. For the
   first ABI, use upstream's unversioned library mode and disable GNU-unique
   emission consistently with the [loader](runtime-loader.md). Test symbol and
   singleton identity across DSOs. Exercise iostreams, C++20 containers,
   filesystem, threads, atomics, TLS destructors, static initialization, RTTI
   and an exception crossing a shared-library boundary with SHSTK active.
   Verify unwind metadata discovery and lifetime, including a dynamically
   loaded DSO. Use one shared unwinder across these components.
   [GCC library porting guide](https://gcc.gnu.org/onlinedocs/libstdc%2B%2B/manual/internals.html)

4. **Install the native seed.** Build Tunix-hosted GNU Make, binutils, GCC/G++,
   matching compiler helpers and runtimes. Package GMP, then MPFR, then MPC for
   the native compiler. Use the existing zlib/zstd ports. Ship `cc`, `c++`,
   `cpp`, GAS, ld.bfd, ar, ranlib, nm, objcopy, objdump, readelf, size, strings
   and strip. Install drivers in `/usr/bin`, private compiler executables
   under `/usr/libexec/gcc`, versioned support files under `/usr/lib/gcc`,
   public development headers under `/usr/include`, and shared runtimes on
   the loader's normal path. In a fresh guest compile, link and run a multi-file
   C and C++ project from an ordinary login with no SDK paths in its environment.
   Exercise recursive GNU Make through the FIFO and inherited-pipe jobservers, including interrupted
   builds and token recovery. [GCC prerequisites](https://gcc.gnu.org/install/prerequisites.html)
   and [GNU Make jobserver](https://www.gnu.org/software/make/manual/html_node/POSIX-Jobserver.html)

5. **Bring up the GNU build environment.** Use the ported Bash as
   `CONFIG_SHELL`. Its writable ext2 temporary-file path is exercised by the
   Bash package tests. Qualify it with upstream configure scripts. Reuse
   coreutils, grep, sed, diffutils, findutils, tar and
   decompressors. Supply a qualified awk, GNU patch, M4 and native pkgconf.
   Use the new C compiler to build Perl 5 on Tunix, including the modules
   exercised by autoreconf and Automake. Then port Autoconf, Automake/aclocal
   and Libtool/libtoolize, including Tunix shared-library naming and search
   rules. Start from release tarballs with generated configure scripts. Ship
   Bison, flex and Texinfo for source maintenance. Isolate the exact Autotools
   versions required to regenerate each toolchain release. Qualify
   `autoreconf -fi`, native configure probes, parallel make, check and a
   `DESTDIR` install on a project containing an executable and a shared library.
   Rebuild a real release port separately. [Autoconf dependencies](https://www.gnu.org/software/autoconf/)
   and [Automake distribution workflow](https://www.gnu.org/software/automake/manual/automake.html)

6. **Qualify LTO and package delivery.** Test native `lto1`, `lto-wrapper`,
   `liblto_plugin.so` and plugin-aware gcc-ar/gcc-ranlib/gcc-nm using an
   archive whose IR must actually be consumed. Keep bootstrap debugging
   non-LTO until this passes. Verify the production LTO profile separately.
   Publish opt-in development and maintainer package sets through [tpkg](tpkg.md).
   Give CRT, headers, runtime DSOs and development symlinks explicit ownership
   compatible with existing base-image files. Check large payloads, relative
   symlinks, relocatable CRT objects, archives, executable helpers, upgrades
   and lockfile replay on a fresh root. Key compiler artifacts on the target
   specs, runtime ABI, dependency closure and exact LTO toolchain version.
   Compile as an ordinary user into a staging tree. System installation uses
   the existing package transaction and authority. Native source-recipe replay
   also needs a runner: the current Python 3.12+ ports frontend runs on Linux.
   Keep it producing the seed packages and stage a pinned build manifest for
   the native rebuild. Porting the Python frontend is an independent follow-up.
   [GNU ld plugin interface](https://www.sourceware.org/binutils/docs/ld/Plugins.html)

7. **Prove the toolchain rebuilds itself.** On a clean, persistent development
   disk, install the seed and locked sources. Build binutils, the compiler
   prerequisites, GCC and its target runtimes entirely inside Tunix. Run GCC's
   three-stage bootstrap and require the upstream stage-two/stage-three
   comparison to pass. Rebuild Make, the Autotools environment and a current
   Tunix package with the resulting toolchain. Install the package into a fresh
   guest and run its existing tests. Use Tcl, Expect and DejaGnu for upstream
   GCC, G++, libstdc++ and binutils tests, starting with a host-driven guest
   board and reporting failures, expected failures and unsupported cases.
   Record wall time, peak RSS, disk high-water mark and parallel jobserver
   behavior. Size a dedicated build disk and select guest parallelism from
   measurements. GCC's `bootstrap-lean` preserves the comparison while
   reducing temporary disk usage. [GCC native bootstrap](https://gcc.gnu.org/install/build.html)

The initial compiler covers 64-bit C/C++, with one Tunix ABI. Multilib, extra
language frontends, Graphite/ISL, translated diagnostics, sanitizers and GDB
can be selected independently after qualification. Compilers and build tools
run as ordinary userspace programs. Kernel work belongs in generally useful
exec, VM or filesystem interfaces exposed by the tests.

## Build-limit audit

| Interface | Finding and disposition |
| --- | --- |
| Executable size and image quotas | Disk exec and DSO loading use leased inode metadata and the normal page cache. The existing budgets for full-file copies protect real kernel allocations. |
| ELF geometry and metadata | The host GCC 15.2 `cc1plus` has a 1.61 MiB dynamic string table. Dynamic symbols, strings and relocations are now bounded by readable mapped segments. PIE and DSO extents use available user VA. Static PIE checks each relocation table against file-initialized segment bytes. The SDK fixture executes a static PIE with 44,000 relative relocations and IFUNC startup. |
| Process launch | Exec, libc's variadic wrappers and shell fallback accept the 512 KiB aggregate budget. Spawn grows beyond its 32 inline actions. Existing file descriptor inheritance and CLOEXEC rules apply. |
| Vectored I/O | The native limit was 16. File and socket operations now accept 1024 entries. Small lists stay inline. FreeBSD also publishes IOV_MAX=1024. |
| Descriptors | Segmented allocation supports 1024 slots per process. Linux exposes a configurable hard ceiling and RLIMIT_NOFILE. Tunix still needs a per-process soft/hard limit and a larger sparse ceiling if builds hit EMFILE. A ceiling increase must account for libc dispatch arrays, select's fd_set ABI and descriptor transfer. |
| Pipes and processes | Pipes buffer 16 KiB and support atomic 4 KiB writes. Make's pipe jobserver exchanges single-byte tokens. Default scheduler builds admit 1024 processes and 4096 threads system-wide. Measure build concurrency and blocked pipe time before changing these budgets. |
| Build shell | The packaged Bash supports temporary files on ext2 and handles a 12,000-byte here-document in the native guest. |
| Paths, dependencies and packaging | Loader basenames and explicit absolute plugin paths now use the native component and path limits of 255 and 4095 bytes. The loader allows 32 program headers, 16 startup objects and 64 KiB per TLS template. The Linux host's cc1plus has 15 program headers and nine direct dependencies. Measure the entire Tunix dependency graph, including transitive libraries. The native package validator currently accepts ET_DYN as an ELF payload. Wave 8.6 needs a separate development-file policy for ET_REL CRT objects. |

Linux distinguishes its per-process FD resource limit from the system ceiling.
[Linux filesystem limits](https://docs.kernel.org/admin-guide/sysctl/fs.html) and
[FreeBSD public limits](https://github.com/freebsd/freebsd-src/blob/main/sys/sys/syslimits.h).
