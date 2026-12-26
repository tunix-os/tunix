#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Make a relocatable, offline native compiler build fixture from the patched release."""

import argparse
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

import tomllib
from project import export_project
from sources import HOST, RG, TARGET, registry_packages, release, unpack


def stage(work, out):
    source = work / 'src'
    env = dict(
        os.environ, RUSTC=str(work / 'bootstrap' / HOST / 'stage1/bin/rustc'), RUSTC_BOOTSTRAP='1'
    )
    cargo = env.get('RUST_HOST_CARGO', 'cargo')
    # Use Cargo to restrict the bootstrap workspace to rustc's dependency
    # closure. Keep exact upstream resolutions, including non-host platforms.
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        tree = Path(tmp)
        for name in ('compiler', 'library', 'src/rustc-std-workspace', 'src/build_helper'):
            shutil.copytree(source / name, tree / name, symlinks=True)
        for name in (
            '.cargo/config.toml',
            'Cargo.lock',
            'git-commit-info',
            'src/version',
            'LICENSE-APACHE',
            'LICENSE-MIT',
        ):
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / name, tree / name)
        shutil.copyfile('tools/rust/compiler-env.sh', tree / 'compiler-env.sh')
        manifest = (source / 'Cargo.toml').read_text()
        manifest = manifest[: manifest.index('members =')] + 'members = ["compiler/rustc"]\n'
        (tree / 'Cargo.toml').write_text(manifest)
        (tree / 'vendor').symlink_to(source / 'vendor', target_is_directory=True)
        subprocess.run(
            [
                cargo,
                'metadata',
                '--offline',
                '--format-version=1',
                '--filter-platform',
                TARGET,
            ],
            cwd=tree,
            env=env,
            stdout=subprocess.DEVNULL,
            check=True,
        )
        (tree / 'vendor').unlink()
        (tree / 'vendor').mkdir()
        locked = tomllib.loads((source / 'Cargo.lock').read_text())['package']
        upstream = {(p['name'], p['version'], p.get('checksum')) for p in locked}
        for package in tomllib.loads((tree / 'Cargo.lock').read_text())['package']:
            name, version = package['name'], package['version']
            if (name, version, package.get('checksum')) not in upstream:
                raise ValueError(f'pruning changed a locked dependency: {name} {version}')

        # The library is a separate workspace. Include its own dependency
        # closure so the new compiler can build a private standard library.
        crates = {}
        for lock in (tree / 'Cargo.lock', tree / 'library/Cargo.lock'):
            for key, _, checksum in registry_packages(lock):
                if crates.setdefault(key, checksum) != checksum:
                    raise ValueError('conflicting locked crate: ' + key)
        for key in sorted(crates):
            shutil.copytree(source / 'vendor' / key, tree / 'vendor' / key, symlinks=True)
        for manifest in ('Cargo.toml', 'library/Cargo.toml'):
            subprocess.run(
                [cargo, 'metadata', '--frozen', '--format-version=1', '--manifest-path', manifest],
                cwd=tree,
                env=env,
                stdout=subprocess.DEVNULL,
                check=True,
            )
        archive(tree, out)


def application(base, work, out):
    # Exercise the SDK export on a complete program whose dependency graph
    # extends beyond the compiler distribution's crates.
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        unpack(release(base / 'dist', 'ripgrep'), Path(tmp))
        source = Path(tmp) / ('ripgrep-' + RG)
        export_project(work, base / 'dist', source / 'Cargo.lock', source / 'dependencies')
        archive(source, out)


def archive(tree, out):
    subprocess.run(
        [
            'tar',
            '--sort=name',
            '--mtime=@0',
            '--owner=0',
            '--group=0',
            '--mode=u+rwX,go+rX,go-w',
            '-cf',
            out,
            '-C',
            tree,
            '.',
        ],
        check=True,
    )


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('work', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    stage(args.work.resolve(), args.output.resolve())
