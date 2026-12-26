#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Explicit Rust builds. No implicit toolchain rebuilds in the system image path."""

import argparse
import fcntl
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from bootstrap import (
    build_cross,
    check_image,
    host_program,
    merge_packages,
    native_toolchain,
    workspace,
    write_changed,
)
from sources import (
    HOST,
    RG,
    RG_SOURCE,
    ROOT,
    TARGET,
    cargo_config,
    digest,
    release,
    unpack,
    vendor,
)

TESTS = ROOT / 'tests/rust'
HOST_FLAGS = '-Ctarget-cpu=x86-64-v3 -Ctarget-feature=+aes,+adx,+pclmulqdq,+sha,+xsavec,+xsaveopt'
GUEST_LIBS = ('libgcc-s1', 'libstdc++6', 'libm')


def wrappers(base, work):
    """A cross tool always knows its own linker and target, including outside the tree."""
    common = '#!/bin/sh\nset -eu\n. ' + shlex.quote(str(work / 'cross.env')) + '\n'
    compiler = (
        common
        + f'exec "$RUSTC" --target {TARGET} -Clinker="$CARGO_TARGET_X86_64_UNKNOWN_TUNIX_LINKER" "$@"\n'
    )
    cargo = host_program('RUST_HOST_CARGO', 'cargo')
    # Cargo -Z build-std and a hand-written JSON target are both unnecessary.
    # Use the same pinned directory source for native bindings and patched crates.
    runner = work / 'bin/require-tunix'
    write_changed(runner, '#!/bin/sh\necho "Run this target on Tunix: $1" >&2\nexit 126\n', 0o755)
    builder = common + f'export CARGO_BUILD_TARGET={TARGET}\n'
    builder += 'export CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUNNER=' + shlex.quote(str(runner)) + '\n'
    builder += (
        'exec '
        + shlex.join([str(cargo), '--config', str(work / 'src/.cargo/config.toml')])
        + ' "$@"\n'
    )
    write_changed(base / 'bin/rustc-tunix', compiler, 0o755)
    write_changed(base / 'bin/cargo-tunix', builder, 0o755)
    export = shlex.join(
        [
            sys.executable,
            '-B',
            str(ROOT / 'tools/rust/project.py'),
            '--slot',
            str(work),
            '--cache',
            str(base / 'dist'),
        ]
    )
    write_changed(base / 'bin/vendor-tunix', f'#!/bin/sh\nexec {export} "$@"\n', 0o755)
    # Cargo ports select this compiler explicitly. They provide their own
    # isolated SDK and linker, independent of the bootstrap's private sysroot.
    receipt = dict(inputs=digest(work / 'inputs.json'), cargo=str(cargo))
    write_changed(base / 'cross.json', json.dumps(receipt, sort_keys=True) + '\n')


def cargo_build(command, source, dest, jobs, env, target=TARGET, config=None):
    subprocess.run(
        [
            command,
            *(['--config', config] if config else []),
            'build',
            '--release',
            '--frozen',
            '-j',
            str(jobs),
            '--target',
            target,
            '--target-dir',
            dest,
            '--manifest-path',
            source / 'Cargo.toml',
        ],
        cwd=source,
        env=env,
        check=True,
    )


def ripgrep(base, work, env, jobs, target=TARGET):
    source = work / RG_SOURCE
    # Only use the release's actual lock, not the compiler's dependency graph.
    # Shared crates retain the same checksums and the same Tunix port patches.
    if not source.exists():
        with tempfile.TemporaryDirectory(dir=work) as tmp:
            unpack(release(base / 'dist', 'ripgrep'), Path(tmp))
            app = Path(tmp) / ('ripgrep-' + RG)
            vendor(work, base / 'dist', app / 'Cargo.lock', app / 'vendor')
            cargo_config(app / '.cargo')
            app.rename(source)
    # A release tarball has no Git metadata. Never stamp it with the parent
    # Tunix checkout's commit just because the build directory is below it.
    environment = dict(os.environ, **env)
    environment['GIT_CEILING_DIRECTORIES'] = str(work)
    cargo_build(
        host_program('RUST_HOST_CARGO', 'cargo'), source, work / 'rg', jobs, environment, target
    )
    path = work / 'rg' / target / 'release/rg'
    if target == TARGET:
        check_image(path)
    return path


def host_rg(base, work, env, jobs):
    # The upstream manpage generator and the host benchmark use the same
    # Linux build. In particular, never execute a target to generate docs.
    linux = dict(env, CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_RUSTFLAGS=HOST_FLAGS)
    path = ripgrep(base, work, linux, jobs, HOST)
    if 'ld-linux-x86-64.so.2]' not in subprocess.check_output(['readelf', '-Wl', path], text=True):
        raise ValueError(f'expected a Linux host executable: {path}')
    return path


def probes(base, work, packages, rg, jobs):
    dest = base / 'probes'
    bins = dest / 'usr/bin'
    bins.mkdir(parents=True, exist_ok=True)
    merge_packages(dest, packages, GUEST_LIBS)
    obj = work / 'core.o'
    core = bins / 'rust-core'
    subprocess.run(
        [
            base / 'bin/rustc-tunix',
            '--edition=2024',
            '-Cpanic=abort',
            '-O',
            f'--emit=obj={obj},link={core}',
            TESTS / 'core.rs',
        ],
        check=True,
    )
    check_image(obj)
    check_image(core)
    plugin = dest / 'usr/lib/librust_probe.so'
    subprocess.run(
        [
            base / 'bin/rustc-tunix',
            '--edition=2024',
            '-O',
            '--crate-type=cdylib',
            TESTS / 'plugin.rs',
            '-o',
            plugin,
        ],
        check=True,
    )
    check_image(plugin)
    plugin.chmod(0o755)
    for path, name in [(TESTS, 'rust-runtime'), (TESTS / 'async', 'rust-async')]:
        cargo_build(base / 'bin/cargo-tunix', path, work / 'apps', jobs, os.environ)
        binary = work / 'apps' / TARGET / 'release' / name
        check_image(binary)
        shutil.copy2(binary, bins / name)
    shutil.copy2(rg, bins / 'rg')
    bins.chmod(0o755)
    for binary in bins.iterdir():
        binary.chmod(0o755)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        'action', choices=('cross', 'probes', 'packages', 'native', 'selfhost', 'bench')
    )
    for key in ('base', 'sdk', 'packages', 'prefix'):
        parser.add_argument('--' + key, type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)))
    opts = parser.parse_args()
    if opts.jobs <= 0:
        parser.error('jobs must be positive')
    base, sdk, packages, prefix = (
        p.resolve() for p in (opts.base, opts.sdk, opts.packages, opts.prefix)
    )
    # Ninja and Cargo receive the selected job count explicitly. Avoid stale
    # outer jobserver handles in subprocesses spawned by bootstrap.
    for name in (
        'MAKEFLAGS',
        'MFLAGS',
        'CARGO_MAKEFLAGS',
        'RUSTFLAGS',
        'CARGO_ENCODED_RUSTFLAGS',
        'RUSTC_WRAPPER',
        'RUSTC_BOOTSTRAP',
        'CARGO_BUILD_TARGET',
    ):
        os.environ.pop(name, None)
    base.mkdir(parents=True, exist_ok=True)
    # rustc bootstrap, CMake and the guest fixture publish into a shared slot.
    with (base / 'build.lock').open('w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        native = opts.action in ('packages', 'native', 'selfhost')
        work, env = workspace(base, sdk, packages, prefix, native)
        build_cross(work, opts.jobs)
        wrappers(base, work)
        if opts.action == 'cross':
            return
        rg = ripgrep(base, work, env, opts.jobs)
        if opts.action in ('probes', 'bench'):
            probes(base, work, packages, rg, opts.jobs)
            if opts.action == 'bench':
                from benchmark import prepare

                prepare(base, work, env, opts.jobs)
            return
        from packages import assemble

        native_toolchain(work, env, packages, opts.jobs)
        generator = host_rg(base, work, env, opts.jobs)
        write_changed(
            work / 'rg.1', subprocess.check_output([generator, '--generate', 'man'], text=True)
        )
        assemble(base, work, sdk, packages, rg, opts.action)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit('Rust build failed: ' + str(error))
