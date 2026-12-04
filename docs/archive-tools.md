# Archive, compression and supporting utilities {#archive_tools}

The archive/text profile builds upstream tools against Tunix's native libc and SDK.
Packages live on the ext2 root under `/usr`; BusyBox remains the embedded
bootstrap/recovery shell. These are source ports, not Linux binaries.

| Package | Version | Installed profile |
| --- | --- | --- |
| zlib | 1.4 | Shared/static library, header and pkg-config metadata |
| bzip2 | 1.0.8 | libbz2, bzip2/bunzip2/bzcat and bzip2recover |
| xz | 5.8.4 | liblzma, xz/lzma tools, xzdiff/xzgrep and aliases |
| gzip | 1.15 | gzip/gunzip/zcat/zcmp/zdiff/zgrep |
| tar | 1.35 | GNU tar, with POSIX ACL support |
| grep | 3.12 | Basic/extended/fixed pattern matching; no PCRE dependency |
| sed | 4.10 | GNU sed, including inplace editing |
| gawk | 5.3.2 | GNU awk, installed as `gawk` and `awk` in the default demo |
| diffutils | 3.12 | cmp, diff, diff3 and sdiff |
| findutils | 4.11.0 | find and xargs; no locate database |
| which | 2.25 | PATH command lookup |

Recipes pin release URLs and SHA-256 hashes, preserve upstream licenses/manuals
and apply ordered platform patches. Compression libraries install SONAME links
under `/usr/lib`; headers and manuals use `/usr/include` and `/usr/share/man`.
Native PIC, CET, ISA baseline, runtime-selected primitives and optional GCC LTO
remain enabled through the [SDK](ports.md). The libraries' optimized CPU paths
retain upstream feature selection. xz uses native pthreads for threaded codecs.
SDK clients allow hosted compiler builtins, including inline fixed-size memcpy
loads in xz match finding. Remaining out-of-line memory calls retain native IFUNC dispatch.
No host libm, libc, Linux ABI or external locale runtime is linked into Tunix.

## Port boundaries

C/POSIX locale classification is ASCII; filenames/content still preserve raw
bytes. C.UTF-8 enables Unicode character handling through libc. Translations
and locale databases are excluded. GNU tar supports local
files, pipelines, permissions, links and the native POSIX.1e ACL API.
SELinux and arbitrary extended attributes are excluded. Remote tape/rsh access
fails with EOPNOTSUPP. Checkpoint `wait=SIGNAL` uses libc's synchronous signal wait.

The gawk package uses native libm. Its profile omits loadable extensions,
MPFR arithmetic, persistent memory and translations.

Interactive sdiff editing requires a separately ported editor.
`find` has no mounted-filesystem table; predicates depending on that observation
can fail explicitly. The general VFS and statvfs interfaces do not fabricate a
Linux mount table. gzip's gzexe/znew/zforce/zmore and xz's pager wrapper scripts
are excluded from this reviewed profile. The existing BusyBox `less` remains
available directly.

Scripts for compressed search/comparison use native shell,
exec, pipes and GNU command dependencies. Scripts target `/bin/sh`; their build
configuration must not record the development host's Bash path. Executable scripts can use native shebang dispatch through execve, execv and
posix_spawn. Plain executable shell text uses the execvp/execlp ENOEXEC fallback.

Build/test programs never execute Tunix ELF files on the Linux host. zlib and
bzip2 have small native Makefile patches to avoid host-dependent configure/run
probes, retain PIC/static archive support and install only reviewed artifacts.
The other packages use their upstream cross-build machinery. Tunix ELF libraries
currently omit ELF symbol version definitions; SONAME versioning remains intact.

## Validation and performance

```
make -j32 test-userland-tools
make -j32 test-userland-tools-uefi
make -j32 test-userland-tools BUILD_DIR=build/userland-lto USER_LTO=1 KERNEL_LTO=1
make -j32 benchmark-userland BUILD_DIR=build/userland-performance
```

Tests execute real packaged tools on disposable writable ext2 roots. The native
fixture covers shared codec round trips/corrupt streams, popen ownership and
concurrent fork, GNU text/search tools, binary compression and threaded xz,
pax archives with links/metadata/ACLs, and Linux-created compressed archives.
The host independently decodes guest-written archives with Python's codecs and
tar parser, without extracting archive paths onto the host filesystem. e2fsck
checks the resulting guest filesystem.

The separate benchmark times in-memory 8-MiB codec operations, timer control and
5-ms signal delivery. One warm-up precedes three codec iterations. It excludes
disk I/O, verification and data generation from codec timing; it does not measure
whole-system storage throughput. Timer results distinguish query, replacement,
already-disarmed cancellation and an actual arm/cancel pair. Expiry lateness
includes scheduling and syscall cost, not only hardware interrupt precision.
The same source can build on Linux; compare identical library versions, flags,
input and CPU placement before attributing a difference to Tunix.

Performance runs use two vCPUs sequentially, without concurrent builds/stress,
and retain the harness's verified affinity report. Default host pins describe
the 9950X: vCPUs 1/2, helpers 0/8/16/24. Override
`USERLAND_BENCH_VCPUS`/`USERLAND_BENCH_HELPERS` on other hosts. Production LTO is
the benchmark default; explicit USER_LTO/KERNEL_LTO overrides permit comparisons.


## Qualified sample

November 13, 2026, Ryzen 9950X/KVM: BIOS and UEFI, USER_LTO/KERNEL_LTO both off
and both on, passed 5,194 native checks and 87 command executions per run, plus
the static-codec consumer and independent host archive verification. Resulting
ext2 images passed e2fsck. Full host tests, SDK relocation/static/shared/TLS/fork/
reclaim tests, static Bash, and native process/terminal/service regressions passed.
The required MWAITX profile recorded hardware attempts without PAUSE fallback;
AUTO, masked, reference-clock and USB-shell profiles also passed. These emulator
results do not qualify physical hardware or Intel WAITPKG execution.

The production LTO benchmark used two vCPUs pinned to host CPUs 1/2, helpers on
0/8/16/24, a qualified common TSC and no concurrent builds or stress. One sample
of three warmed 8-MiB operations, reported as MiB/s:

| Codec | Tunix encode | Linux encode | Tunix decode | Linux decode |
| --- | ---: | ---: | ---: | ---: |
| zlib | 514 | 535 | 1,429 | 1,408 |
| bzip2 | 22.9 | 23.6 | 92.6 | 100.1 |
| xz | 60.8 | 67.9 | 347.8 | 359.2 |

Linux ran the same workload pinned to CPU 1 on the bare host, using installed
zlib 1.3.1/bzip2 1.0.8/xz 5.8.3; Tunix used the versions above. This is a rough
throughput comparison, not an isolated OS-overhead measurement. Hosted SDK
builtin optimization removed eight-byte memcpy calls from xz match finding;
its encoding time fell from an earlier 593-ms sample to 395 ms for 24 MiB.

For 4,096 timer-control iterations in the same Tunix run, getpid averaged
646 ns, getitimer 869 ns, long-deadline replacement 1,004 ns, already-disarmed
alarm(0) 845 ns and an actual arm/cancel pair 1,856 ns. Control samples arm for
60 seconds to exclude expiration from the loop. Separately, 32 parked 5-ms
expirations had mean lateness 22.5 us and maximum 152.4 us. These are sampled
costs including syscall/scheduling overhead, not realtime or tail-latency bounds.
The harness saves serial, structured userland metrics and verified affinity
reports under BUILD_DIR/ports-vm/sdk-results; later runs replace that profile.
