# Native GNU Bash

The disk package installs GNU Bash 5.3.20 at `/usr/bin/bash`. Type `bash` in
`make demo` to start it. Fresh disk roots provide `/bin/bash` for script
interpreters. Zsh is the default login shell and BusyBox supplies `/bin/sh`.

## Disk shell

Bash uses the native dynamic loader, libc, shared GNU Readline and terminfo.
Readline editing, persistent history, filename and programmable completion use
the ordinary terminal descriptors. Job control uses process groups,
`tcsetpgrp`, signals and `waitpid` with [terminal-srv](terminal-userland.md).
Interactive shells read `/etc/bash.bashrc` followed by the user's startup
file. On fresh images `/etc/profile` sources the system Bash settings for an
interactive Bash login. The prompt shows the username, hostname and working
directory. The system settings enable appended history, the `u` alias, and
colored `ls` when GNU coreutils is installed. Users can override the defaults
in their Bash startup files.

Scripts have indexed and associative arrays, regular expression matching,
extended globs, pipelines, coprocesses and `mapfile`. Short here-documents
use a pipe. Larger ones use Bash's upstream temporary-file code, including
exclusive creation, permission checks and unlink. `TMPDIR` can point to a
writable ext2 directory. The wall-clock variables `EPOCHSECONDS` and
`EPOCHREALTIME`, time formatting with `printf '%(%Y)T'`, timed reads and
`TMOUT` use the native libc clock and timer interfaces.

Bash handles `/dev/tcp/HOST/PORT` and `/dev/udp/HOST/PORT` in redirections
through the resolver and socket APIs backed by [network-srv](network-internet.md).
These names are interpreted by the shell. Loadable builtins use eager ELF
binding and the shell's exported symbols. To try the packaged builtin, run

```sh
enable -f /usr/lib/bash/basename basename
basename /usr/bin/bash
enable -d basename
```

The target uses its C/POSIX byte locale. The supported substitutions include
`$(...)`, here-strings and coprocess pipes. The streaming `<(...)` and
`>(...)` forms require a descriptor filesystem or named FIFOs and are disabled,
as in the [zsh port](terminal-userland.md).

## Standalone shell

`make run BASH=1` embeds a static PIE at `/bin/bash`, launched with
`--noprofile --norc -i`. The shell has the same native clock, temporary-file,
script and job-control interfaces. The embedded root is read-only, so a large
here-document needs a writable temporary directory. This build uses the
terminal's canonical editing. The disk package supplies Readline, history,
programmable completion and dynamic builtin loading.

## Building and testing

```sh
make -j32 port-build PORT=bash
make -j32 port-test PORT=bash
make -j32 test-bash-tools-uefi
make -j32 test-bash
```

The source pin and the checksums for GNU's patches 001–020 are in
`ports/bash/upstream.json`. Both builds use those sources and the local
patch series. The disk package uses the [cross SDK](ports.md), the common
userspace ISA policy and CET shadow stacks. Configure uses the target
dependency sysroot and explicit cross answers for job control and Readline.

The disk tests run a Bash shebang script, a 12,000-byte here-document, dynamic
builtin loading and unloading, native TCP/IPv6 and UDP/IPv4 loopback transfers,
and an interactive shell through real keyboard events. The interactive checks
cover editing, history recall, tab completion, stopping a foreground job and
resuming jobs in either the foreground or background. `test-bash` separately
boots the static profile and exercises the read-only root, command execution,
timeouts and EOF.
