# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build installed copyright notices from the pinned sources and Cargo dep-info."""

import re
from collections import defaultdict
from pathlib import Path

import tomllib
from sources import HOST, PINS, RG_SOURCE, TARGET


def linked(directory):
    # Don't guess the set from Cargo.lock. It includes mutually exclusive
    # platform dependencies and excludes path packages in other workspaces.
    keys = set()
    for info in directory.glob('*.d'):
        keys.update(re.findall(r'/vendor/([\w.+-]+)/', info.read_text(errors='replace')))
    return keys


def license_files(path):
    for file in sorted(path.iterdir()):
        if file.is_file() and file.name.upper().startswith(
            ('LICENSE', 'LICENCE', 'COPYING', 'COPYRIGHT', 'UNLICENSE', 'NOTICE')
        ):
            yield file


def notice(work, name, sdk_crates=(), *, application=None):
    """Keep each attribution and concatenate identical legal text only once."""
    source = work / 'src'
    pin = PINS['ripgrep' if name == 'ripgrep' else 'rust']
    parts = ['Source: ' + pin['url'], 'SHA256: ' + pin['sha256']]
    texts = defaultdict(list)

    def include(file, owner):
        texts[file.read_text(errors='replace').strip()].append(owner + '/' + file.name)

    def component(path, owner):
        for file in license_files(path):
            include(file, owner)

    if name.startswith(('libllvm', 'llvm-')):
        component(source / 'src/llvm-project/llvm', 'llvm')
    else:
        component(source, 'rust')
        app = application or work / RG_SOURCE
        dep_info = Path(TARGET) / 'release/deps'
        deps = linked(work / 'bootstrap' / HOST / 'stage1-std' / dep_info)
        if application:
            # The normal port workflow already collects the top-level
            # license. Add Rust std and crates linked into this executable.
            deps.update(linked(app.parent / 'target' / dep_info))
        elif name == 'ripgrep':
            component(app, name)
            deps.update(linked(work / 'rg' / dep_info))
        elif name == 'tunix-rust-dev':
            deps.update(sdk_crates)
        elif name in ('cargo', 'rust-clippy', 'rustfmt', 'rustc'):
            if name == 'cargo':
                component(source / 'src/tools/cargo', name)
                deps.update(linked(work / 'cargo-target' / dep_info))
            else:
                if name == 'rustc':
                    deps.update(linked(work / 'native' / dep_info))
                else:
                    component(source / 'src/tools' / name.removeprefix('rust-'), name)
                deps.update(linked(work / 'tool-target' / dep_info))
        for key in sorted(deps):
            crate = app / 'vendor' / key
            if not (application or name == 'ripgrep') or not crate.is_dir():
                crate = source / 'vendor' / key
            metadata = tomllib.loads((crate / 'Cargo.toml').read_text())['package']
            license = metadata.get('license') or metadata.get('license-file')
            parts.append(f'Crate: {key} ({license})')
            component(crate, key)
            for component_name in ('libgit2', 'libssh2', 'capstone'):
                if key.startswith(component_name + '-sys-'):
                    component(crate / component_name, key + '/' + component_name)
    for text, owners in texts.items():
        parts += ['', 'Files: ' + ' '.join(owners), text]
    return '\n'.join(parts)
