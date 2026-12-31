# Confined Linux workers {#linux_abi}

Use `linux-run` to run a **Linux x86-64 ELF program** and its libraries in
a separate Tunix process. This experimental runtime targets command-line
programs, CPython extensions and selected Wayland clients. It is opt-in.
Ordinary Tunix exec, the native loader and the demo installation keep their
usual behavior.

Each worker starts with a private filesystem view, an explicit set of
executable sources and a limit on what it can acquire. Start small. For
example, a program reading stdin and writing stdout needs no host directory
or socket grant.

## Install and run

1. Build the [optional packages](tpkg.md#linux-runtime-packages) on a
   [suitable Linux host](linux-qualification.md) with `make -j32 lx-packages`.
   Copy the desired group from `build/lx/packages/` to Tunix.
2. Install the selected archives together as root. For example, in a directory
   containing only the trusted runtime packages, run `tpkg add linux-*.tpkg`.
3. Run the application as a regular user. By default the program path
   belongs to the installed Linux runtime. In a directory projection, the first path
   belongs to the native caller and the second is the guest mount point.

```sh
linux-run /usr/bin/echo hello
linux-run /usr/bin/python3.13 -I -B -c 'import ssl, sqlite3'
linux-run --read-only . /input -- /usr/bin/ls /input
linux-run --children -- /bin/sh -c 'echo hello | cat'
linux-run --dns -- /usr/bin/python3.13 -I -B -c \
    'import socket; print(socket.getaddrinfo("localhost", 443))'
```

| Package | Contents |
| --- | --- |
| `linux-run` | Native supervisor and `linux-run(1)`. Can also run a static program without the runtime. |
| `linux-runtime` | Adapted GNU loader, glibc 2.43, common providers, locale data, resolver and optional direct transport. |
| `linux-utils` | Selected Linux utilities, Git, Bash and `/bin/sh`. |
| `linux-python3` | Distribution CPython 3.13 and its standard library. |
| `linux-python3-pip` | Pure Python pip, available via `python3.13 -m pip`. |
| `linux-python3-markupsafe` | Linux extension rebuilt from source with CET. |
| `linux-python3-wheels` | Optional qualification candidates from `LX_WHEELS=1`. Installation grants no approval. |
| `linux-desktop` | With `LX_DESKTOP=1`, Wayland, GTK and Qt clients and their providers. Add `LX_RENDER=1` for Mesa and EGL. |

### Input, output and temporary files

The installed runtime lives under `/linux`. The worker sees it as read-only
`/`, so `linux-run /usr/bin/python3.13` selects `/linux/usr/bin/python3.13`
on Tunix. A missing runtime or catalog entry fails the launch. There is no
fallback to native paths. The worker gets a private, pageable `/tmp` and a small `/dev`
with null, zero, random sources and aliases for its own file descriptors.
`/proc/self` provides information about the caller, including its executable,
status, mappings, auxiliary vector, task IDs and descriptors.

| Option | Effect |
| --- | --- |
| `--installed` | Explicitly select the default runtime at `/linux`. |
| `--runtime DIR` | Use a prepared runtime tree instead of the installed one. |
| `--external` | Use a native path to one additional Linux program. Only its executable descriptor crosses the boundary. Its guest name is `/app/BASENAME`. |
| `--read-only DIR /input` | Project one caller directory at an existing guest mount point. The target can be another absolute directory. |
| `--read-write DIR /work` | Permit changes under that projection, subject to normal file permissions. Changes persist. Use dedicated data directories. |
| `--cwd /work` | Select the initial working directory inside the worker. |
| `--no-tmp` | Omit temporary storage. Projecting a directory at `/tmp` also replaces the private mount. |
| `--compat` | Pass existing read-only compatibility views at `/run/compat/proc` and `/sys`. Requires the supervisor to have access to those views already. |

Temporary mounts are private to the worker tree, noexec, nosuid and nodev.
They survive worker fork and exec. File data uses the same pageable backing
as shared memory. Closing the last view retires its names. Neither scratch
space nor a writable projection can authorize new executable pages.

### Additional authority

Only enable what a particular program needs. Rights on individual objects,
account permissions and the supervisor's own ceiling still apply.

| Option | Additional access |
| --- | --- |
| `--children` | Separate child processes, signaling descendants and exec of cataloged programs. Ordinary pthreads work without this option. |
| `--dns` | Hostname resolution via the selected `network-srv` provider. |
| `--network` | Internet sockets and name resolution, without network administration. |
| `--local` | Named Unix sockets inside the worker's view. Unnamed pairs need no name lookup. |
| `--ipc` | Domain-local named IPC, including System V objects. With private scratch space, also provides `/dev/shm`. |
| `--fd-passing` | Transfer descriptors with ancillary data, subject to per-object checks. |
| `--tty` | Change attributes and window size on the delegated stdin PTY slave. The supervisor saves and restores terminal settings. |
| `--session-bus` | Connect to the caller's specific D-Bus listener at guest `/run/bus`. Replacing the host listener does not redirect the grant. |
| `--wayland` | One preconnected Wayland stream on FD 3. The login's runtime directory stays private. |
| `--render` | Request a render channel and map only the transfer or coherent buffers offered to this process image. No seat, display lease, device registers or raw hardware handles. |

The last three options also permit descriptor passing. They enable real
desktop interactions, including the operations allowed by the compositor
or bus. Review the peer's policy before granting them.

### Desktop examples

From a Tunix Wayland session, try the Qt or GTK sample in `linux-desktop`.
Each application gets its own connection. The directory mapped at `/work`
is its writable home, including its font cache.

```sh
mkdir -p lx-home
linux-run --wayland --read-write lx-home /work -- /usr/bin/lx-qt
linux-run --wayland --read-write lx-home /work -- /usr/bin/lx-gtk
```

For a build with `LX_RENDER=1` and an active render provider, try
`linux-run --wayland --render -- /usr/bin/lx-window-egl`.
The sample resizes its surface and exits. Ordinary Wayland clients can
use software buffers without a render grant.

The GNU ABI build of Mesa uses the same [render provider](render-contract.md)
and mapped command payloads as native clients. It sends requests over the
control socket and can wait for a device timeline point there. The optional
native submission queues and combined event wait require Tunix libc.
Building this variant needs host development headers and libraries for
Mesa's enabled platforms, including Xlib/XCB and the XCB extensions.

## CPython and pip

Load a Linux extension in **Linux CPython**. Native applications can exchange
data with that process. A Linux DSO cannot be imported into native Python.
For a pure Python wheel, use a writable project directory and a local archive.
The following example assumes the wheel is already in the current directory.

```sh
mkdir -p python-work
linux-run --read-only . /input --read-write python-work /work \
    -- /usr/bin/python3.13 -I -B -m pip --isolated --disable-pip-version-check \
    install --no-index --no-cache-dir --no-deps --no-compile \
    --target=/work/site /input/packaging-25.0-py3-none-any.whl
linux-run --read-write python-work /work -- /usr/bin/python3.13 \
    -I -B -c 'import sys; sys.path.insert(0, "/work/site"); import packaging'
```

For a virtual environment, use `venv --without-pip` with symlinks and install
into its site directory. Pass `--argv0 /work/env/bin/python3.13` while still
launching `/usr/bin/python3.13`. The alias selects Python's environment.
Executable selection and measurement use the original catalog entry.

Pure Python code can use all rights of its interpreter. A pip install of
a native extension adds data only. Supply the Linux DSOs and their dependencies
through the catalog. Rebuild missing CET support where possible. See
[qualification and testing](linux-qualification.md) for the narrower,
explicitly approved exception for unmarked libraries.

### Project-local extensions

For a trusted, SHSTK-declaring CPython extension, give the loader the
absolute guest name Python uses and the corresponding Tunix file. For
example, given a directory `site` containing an importable `sample.so`,

```sh
linux-run --read-only site /input \
    --library /input/sample.so site/sample.so \
    -- /usr/bin/python3.13 -I -S -B -c \
    'import sys; sys.path.insert(0, "/input"); import sample'
```

Use the exact filename, including the ABI suffix when present. Repeat
`--library` for additional DSOs absent from the runtime. Detect missing
providers and version conflicts with [offline checks](linux-qualification.md).
A projection lets Python enumerate files. Only pinned executable sources can
supply machine code. These options cannot approve an unmarked extension.

## Supervisor and loader contract

For independent programs build `make -j32 linux-run` and, for dynamic
programs, `make -j32 lx-glibc`. Use `--standalone` for a static executable or `--interpreter`
for a dynamic one. Both bypass the installed runtime. Pass the adapted loader and each DSO explicitly.

```sh
linux-run --standalone ./my-static-program
linux-run --interpreter ./ld.so --library /lib/libc.so.6 ./libc.so.6 \
    -- ./echo hello
```

The same runtime catalog can support static and dynamic programs. Only a
program with an accepted `PT_INTERP` gets the pinned interpreter. Static
programs receive `AT_BASE` zero, including when launched via `--external`.

Native supervisors use `tunix_worker_spawn()` or
`tunix_worker_spawn_limited()` with `TU_WORKER_LINUX_X86_64`. Initialize
`tunix_linux_worker.base.size` to the size of the enclosing structure
when using its extra fields. Follow the [worker descriptor rules](confinement.md).
The worker receives no service identity, profile grants, set-ID transition
or JIT authority. See [workload controls](workload-resources.md) for resource limits.

| Boundary | Contract |
| --- | --- |
| Selection | The kernel fixes the ABI before publishing the process. Descendants cannot switch it. Unknown calls, including x32, return `ENOSYS`. |
| Startup | Static ET_EXEC, self-relocating static PIE or an executable requesting `/lib64/ld-linux-x86-64.so.2`. The supervisor supplies the actual interpreter by descriptor. |
| Lookup | Each `etc/linux-run.d/*.list` entry is `exec /path` or `dso /path`. The launcher pins sources beneath the runtime root without following symlinks. Reopens get independent positions on the retained images. |
| Execution | glibc resolves dependencies, IFUNC, relocations, TLS and RELRO. `TU_LX_MAP_IMAGE_V1` requests a complete validated library mapping from a retained source. Ordinary FDs and raw executable `mmap` or `mprotect` cannot substitute. |
| Memory | Randomized image and heap placement, `brk`, native file and anonymous mappings, COW, shared memory and growable hardware shadow stacks. |
| Process creation | Pthreads share process state. Separate process creation uses private memory. The adapted glibc spawn path suspends the calling thread and shares only the result word needed to report child setup errors. |
| Signals | Linux register and mask layout, alternate stacks and nested delivery. The kernel owns extended state and validates the return frame and shadow stack. No editable FP state. |
| I/O | VFS, descriptor rights, event sets, epoll, signalfd, timerfd, sockets and terminal operations reuse Tunix objects. No arbitrary Linux device ioctl interface. |

Linux `siglongjmp` can unwind a signal handler without returning through
the kernel. When delivering or returning from a signal, Tunix drops saved
frames that the hardware shadow stack has unwound. An interrupted signal
restorer keeps its frame. This supports nested handlers on the normal or
alternate signal stack. User-managed shadow-stack switching is unsupported.

`kernel/sys/linux_calls.inc` lists the supported entries. Shared calls go
through Tunix permission checks. Translations handle differing layouts,
numbers or narrower operations. A listed syscall need not support every
Linux flag. Linux user namespaces, `ptrace`, arbitrary credentials,
executable anonymous mappings and a global Linux procfs are outside this ABI.
Applications must tolerate `ENOSYS` for restartable sequences (`rseq`)
and NUMA memory policy (`mbind`).

### Fast paths

The Linux vDSO reads the Tunix clock page. The adapted glibc can also use
`libtunix-transport.so.1` for eligible Unix, network and terminal I/O.
The module shares native enrollment, checked copies, wait qualification
and revocation logic. The kernel checks rights on enrollment. Missing or
retired bindings fall back to mediated operations when safe to retry.
Raw Linux syscall instructions still follow the Linux dispatch table.

`--no-direct` omits the optional preload for comparisons. It changes no
authority. It does not disable the clock page.
