# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Shared native Rust package catalog. Reading it never runs bootstrap tools."""

import json
import os
from pathlib import Path

import tpkg

ROOT = Path(__file__).resolve().parents[1]
RECIPE = ROOT / 'ports/rust'
PINS = json.loads((RECIPE / 'sources.json').read_bytes())
RUST = PINS['rust']['version']
LLVM = PINS['rust']['llvm']
RG = PINS['ripgrep']['version']
STD = 'libstd-rust-' + RUST.rsplit('.', 1)[0]
LLVM_MAJOR = LLVM.split('.')[0]
LIBLLVM = 'libllvm' + LLVM_MAJOR
DEVLLVM = 'llvm-' + LLVM_MAJOR + '-dev'

# The compiler, driver and Rust metadata have no independent stable ABI.
# Applications such as rg link libstd statically and do not need rustc installed.
SPLITS = {
    LIBLLVM: (LLVM, ['libstdc++6', 'libgcc-s1', 'libm']),
    DEVLLVM: (LLVM, [LIBLLVM + '=' + LLVM, 'libstdc++-15-dev', 'libm-dev']),
    STD: (RUST, ['libgcc-s1']),
    'libstd-rust-dev': (RUST, [STD + '=' + RUST, 'tunix-devel', 'libgcc-15-dev', 'libm-dev']),
    'rustc': (RUST, ['libstd-rust-dev=' + RUST, LIBLLVM + '=' + LLVM, 'gcc']),
    'cargo': (RUST, ['rustc=' + RUST, 'libcurl4t64', 'libssl3t64', 'libm', 'zlib1g']),
    'rustfmt': (RUST, ['cargo=' + RUST, 'libm']),
    'rust-clippy': (RUST, ['cargo=' + RUST]),
    'tunix-rust-dev': (RUST, ['cargo=' + RUST]),
    'ripgrep': (RG, ['libgcc-s1']),
}


def recipes():
    """One regular binary port per output, all from the same pinned release."""
    for name, (version, deps) in SPLITS.items():
        upstream = PINS['ripgrep' if name == 'ripgrep' else 'rust']
        yield dict(
            version=1,
            name=name,
            package_version=version,
            source=dict(kind='rust-product', **upstream),
            build_system='rust-product',
            runtime_dependencies=deps,
            host_tools=[],
        )


def profile():
    # These are finished native products. Their codegen profile comes from
    # the Rust target and release, independently of the image builder's GCC
    # LTO choice. The tpkg target and runtime ABI are still checked separately.
    return dict(compiler='rustc', release=PINS['rust'])


def compiler_inputs():
    """Shared bootstrap pin. Host tools and generated bindings live in the slot receipt."""
    tools = ROOT / 'tools/rust'
    paths = [
        *RECIPE.rglob('*.patch'),
        tools / 'compiler-env.sh',
        tools / 'llvm-config-cross',
        tools / 'llvm.sh',
        *tools.rglob('*.cmake'),
        tools / 'bindings.py',
        tools / 'sources.py',
        ROOT / 'tools/tpkg-target.json',
    ]
    return {str(p.relative_to(ROOT)): tpkg.file_hash(p) for p in sorted(paths)}


def cross_tools():
    """Resolve the explicitly prepared compiler only on an actual source build."""
    base = Path(os.environ.get('RUST_CROSS_DIR') or ROOT / 'build/rust').resolve()
    receipt = base / 'cross.json'
    missing = 'prepare the Tunix Rust cross compiler with make rust-cross'
    if not receipt.exists():
        raise ValueError(missing)
    saved = json.loads(receipt.read_bytes())
    key = saved['inputs']
    if not tpkg.SHA256.fullmatch(key):
        raise ValueError('invalid Rust cross compiler receipt')
    slot = base / 'slots' / (RUST + '-' + key[:20])
    source = slot / 'inputs.json'
    if not source.is_file() or tpkg.file_hash(source) != key:
        raise ValueError(missing)
    inputs = json.loads(source.read_bytes())
    if inputs['rust'] != PINS['rust'] or not compiler_inputs().items() <= inputs.items():
        raise ValueError('Rust source or patches changed; ' + missing)
    return dict(path=str(slot), sha256=key, cargo=saved['cargo'])


def producer_inputs(name):
    """Identify what generated a saved binary without requiring a bootstrap tree."""
    paths = [
        ROOT / 'tools/rust' / script
        for script in (
            'bootstrap.py',
            'build.py',
            'libc.h',
            'libc.rs',
            'native.sh',
            'notices.py',
            'packages.py',
        )
    ]
    if name == 'tunix-rust-dev':
        paths.extend((ROOT / 'userspace/rust').glob('*/Cargo.toml'))
        paths.extend((ROOT / 'userspace/rust').glob('*/src/*.rs'))
        paths.extend(ROOT / 'tests/rust' / path for path in ('Cargo.lock', 'async/Cargo.lock'))
    return compiler_inputs() | {str(p.relative_to(ROOT)): tpkg.file_hash(p) for p in sorted(paths)}


def saved(recipe):
    """A local archive is a candidate only. The resolver checks it like a cache hit."""
    root = Path(os.environ.get('RUST_PRODUCTS') or ROOT / 'build/rust/packages')
    filename = f'{recipe["name"]}-{recipe["package_version"]}.tpkg'
    index = json.loads((root / 'index.json').read_bytes())
    digest = index['archives'][filename]
    if not isinstance(digest, str) or not tpkg.SHA256.fullmatch(digest):
        raise ValueError('invalid Rust archive digest for ' + filename)
    return digest, root / filename
