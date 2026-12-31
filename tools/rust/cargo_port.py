# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build a locked Cargo port in the ports workflow's private target SDK."""

import json
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

from notices import notice
from sources import HOST, TARGET, apply, cargo_config, checksum, vendor


def dependencies(slot, recipe, source):
    """Share verified crates read-only. Patch only a private copy, never the compiler."""
    lock = source / 'Cargo.lock'
    if (recipe / 'Cargo.lock').is_file():
        shutil.copyfile(recipe / 'Cargo.lock', lock)
    crates = source / 'vendor'
    vendor(slot, slot.parent.parent / 'dist', lock, crates)
    for patch in sorted((recipe / 'crates').glob('*.patch')):
        crate = crates / patch.stem
        if crate.is_symlink():
            shared = crate.resolve(strict=True)
            crate.unlink()
            shutil.copytree(shared, crate)
        original = json.loads((crate / '.cargo-checksum.json').read_bytes())['package']
        apply(crate, patch.resolve())
        checksum(crate, original)
    cargo_config(source / '.cargo')


def build(source, recipe, sdk, cc, slot, cargo, notices):
    # The compiler's sysroot supplies Rust std. The C compiler and linker
    # must see only this port's declared C dependencies, including for cc-rs.
    metadata = json.loads((sdk / 'sdk.json').read_bytes())
    if (
        metadata['target'] != TARGET
        or subprocess.check_output([cc, '-dumpmachine'], text=True).strip() != TARGET
    ):
        raise ValueError('Cargo ports require the Tunix GCC cross compiler')
    app = Path.cwd()
    tree = app / 'source'
    shutil.copytree(source, tree, symlinks=True)
    dependencies(slot, recipe, tree)
    linker = app / 'tunix-gcc'
    linker.write_text(
        '#!/bin/sh\nexec ' + shlex.join([str(cc), '--sysroot=' + str(sdk / 'sysroot')]) + ' "$@"\n'
    )
    linker.chmod(0o755)
    rustc = slot / 'bootstrap' / HOST / 'stage1/bin/rustc'
    lto = '-flto' in metadata['flags']
    ar = cc.with_name(TARGET + ('-gcc-ar' if lto else '-ar'))
    # Cargo compiles build scripts and procedural macros for the host. Do
    # not leak a target CC or AR into them or inherit a user Cargo config.
    env = os.environ.copy()
    jobs = re.search(r'(?:^| )-j(\d+)', env.get('MAKEFLAGS', ''))
    flags = [
        flag
        for flag in metadata['flags']
        if flag.startswith(('-m', '-fcf-protection=', '-fstack-clash-protection'))
    ]
    flags.extend(shlex.split(env.get('CFLAGS', '')))
    if lto:
        # cc-rs bundles native archives into Rust rlibs. Keep a native copy
        # as well as IR so rustc's intermediate tools can read the members.
        flags.extend(['-flto', '-ffat-lto-objects'])
    for key in list(env):
        if key.startswith(('CARGO_', 'RUST')) or key in (
            'CC',
            'CXX',
            'AR',
            'LD',
            'NM',
            'RANLIB',
            'CFLAGS',
            'CXXFLAGS',
            'LDFLAGS',
            'STRIP',
            'PKG_CONFIG',
            'MAKEFLAGS',
            'MFLAGS',
            'UPDATE_CAPSTONE_BINDINGS',
        ):
            env.pop(key, None)
    env.update(
        CARGO_PROFILE_RELEASE_LTO='fat' if lto else 'off',
        CARGO_PROFILE_RELEASE_OPT_LEVEL=str(metadata.get('optimization', {}).get('level', 2)),
        CARGO_HOME=str(app / 'cargo-home'),
        CARGO_NET_OFFLINE='true',
        GIT_CEILING_DIRECTORIES=str(app),
        RUSTC=str(rustc),
        CARGO_TARGET_X86_64_UNKNOWN_TUNIX_LINKER=str(linker),
        CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUNNER='/bin/false',
        CC_x86_64_unknown_tunix=str(linker),
        AR_x86_64_unknown_tunix=str(ar),
        CFLAGS_x86_64_unknown_tunix=shlex.join(flags),
        PKG_CONFIG_x86_64_unknown_tunix=str(sdk / 'bin' / (TARGET + '-pkg-config')),
    )
    subprocess.run(
        [
            cargo,
            'build',
            '--release',
            '--frozen',
            '--target',
            TARGET,
            '--target-dir',
            app / 'target',
            '-j',
            jobs[1] if jobs else '1',
        ],
        cwd=tree,
        env=env,
        check=True,
    )
    notices.write_text(notice(slot, recipe.name, application=tree))


if __name__ == '__main__':
    try:
        build(*(Path(arg) for arg in sys.argv[1:]))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit('Cargo port failed: ' + str(error))
