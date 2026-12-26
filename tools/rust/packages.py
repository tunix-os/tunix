# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Publish version-locked native compiler packages, then test the actual archives."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import selfhost
from bootstrap import (
    CARGO_LIBS,
    CROSS_LIBS,
    NATIVE_LIBS,
    TOOLS,
    check_image,
    merge_packages,
    publish,
)
from notices import notice
from sources import (
    HOST,
    ROOT,
    RUST,
    TARGET,
    cargo_config,
    digest,
    registry_packages,
)

# Reuse the normal package format, solver and strict inventory validation.
# ruff: noqa: E402
sys.path.insert(0, str(TOOLS.parent))
import port_notices
import tpkg
import tpkg_abi
import tpkg_image
import tpkg_index
from rust_products import DEVLLVM, LIBLLVM, LLVM_MAJOR, SPLITS, STD
from tpkg_workflow import DEFAULT_CACHE

import ports


def sdk_crates(work):
    crates = {}
    for path in ('tests/rust/Cargo.lock', 'tests/rust/async/Cargo.lock'):
        for key, _, sha in registry_packages(ROOT / path):
            crate = work / 'src/vendor' / key
            if json.loads((crate / '.cargo-checksum.json').read_bytes())['package'] != sha:
                raise ValueError('incompatible SDK crate: ' + key)
            crates[key] = crate
    return crates


def install(root, work, rg, name, crates):
    lib = root / 'usr/lib'
    bin = root / 'usr/bin'
    release = Path(TARGET) / 'release'
    compiler = work / 'native' / release
    tools = work / 'tool-target' / release
    std = work / 'bootstrap' / HOST / 'stage1/lib/rustlib' / TARGET / 'lib'
    (shared,) = std.glob('libstd-*.so')
    llvm = work / 'llvm'
    dylib = (llvm / 'lib/libLLVM.so').resolve(strict=True)

    def image(source, dest):
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, dest)
        dest.chmod(0o755)
        # Discard DWARF only. The loader, rustc and backtraces consume symbols,
        # Rust metadata, unwind tables and GNU property notes.
        subprocess.run([TARGET + '-strip', '--strip-debug', dest], check=True)
        check_image(dest)

    def manual(source):
        man = root / 'usr/share/man/man1'
        man.mkdir(parents=True, exist_ok=True)
        (man / source.name).write_text(source.read_text().replace('<INSERT VERSION HERE>', RUST))

    if name == LIBLLVM:
        image(dylib, lib / dylib.name)
    elif name == DEVLLVM:
        image(llvm / 'bin/llvm-config', bin / 'llvm-config')
        shutil.copytree(work / 'llvm-install/usr/include', root / 'usr/include')
        lib.mkdir()
        for suffix in ('', '-' + LLVM_MAJOR):
            (lib / ('libLLVM' + suffix + '.so')).symlink_to(dylib.name)
    elif name == STD:
        image(shared, lib / shared.name)
    elif name == 'libstd-rust-dev':
        target = lib / 'rustlib' / TARGET / 'lib'
        target.mkdir(parents=True)
        for src in sorted(std.iterdir()):
            if src.is_file() and src != shared:
                shutil.copyfile(src, target / src.name)
        (target / shared.name).symlink_to('../../../' + shared.name)
    elif name == 'rustc':
        image(compiler / 'librustc_driver.so', lib / 'librustc_driver.so')
        image(compiler / 'rustc-main', bin / 'rustc')
        image(tools / 'rustdoc_tool_binary', bin / 'rustdoc')
        for program in ('rustc', 'rustdoc'):
            manual(work / f'src/src/doc/man/{program}.1')
    elif name == 'cargo':
        image(work / 'cargo-target' / release / 'cargo', bin / 'cargo')
        for page in sorted((work / 'src/src/tools/cargo/src/etc/man').glob('cargo*.1')):
            manual(page)
    elif name in ('rust-clippy', 'rustfmt'):
        for tool in (
            ('cargo-clippy', 'clippy-driver') if name == 'rust-clippy' else ('rustfmt', 'cargo-fmt')
        ):
            image(tools / tool, bin / tool)
    elif name == 'ripgrep':
        image(rg, bin / 'rg')
        manual(work / 'rg.1')
    elif name == 'tunix-rust-dev':
        directory = root / 'usr/share/tunix/rust'
        for crate in ('tunix', 'tunix-sys'):
            shutil.copytree(
                ROOT / 'userspace/rust' / crate,
                directory / crate,
                ignore=shutil.ignore_patterns('target', 'Cargo.lock'),
            )
        for key, crate in crates.items():
            shutil.copytree(crate, directory / 'vendor' / key)
        cargo_config(directory / '.cargo')
    else:
        raise ValueError('unknown output: ' + name)
    license = notice(work, name, crates)
    license += '\n\n' + port_notices.project(name)
    port_notices.install(root, name, license)
    for path in root.rglob('*'):
        if not path.is_symlink():
            path.chmod(0o755 if path.is_dir() or path.stat().st_mode & 0o111 else 0o644)


def dependencies(sdk, packages):
    # Existing installations can predate recorded interfaces. Inspect the
    # payload in that case, exactly as the native ports workflow does.
    interfaces = {'@runtime': tpkg_abi.runtime_interface(sdk / 'sysroot/lib/libc.so.1')}
    for name in ('libstdc++6', 'libgcc-s1', 'libm', 'libcurl4t64', 'libssl3t64', 'zlib1g'):
        meta = json.loads((packages / name / 'manifest.json').read_bytes())
        interfaces[name] = meta.get('interfaces') or tpkg_abi.public_interface(
            tpkg_abi.scan(packages / name / 'root', meta['files'])
        )
    return interfaces


def cached_archives(directory, key, interfaces):
    """Validate all splits against the current providers before reusing any."""
    index = directory / 'index.json'
    if not index.is_file():
        return None
    expected = {f'{name}-{version}.tpkg': name for name, (version, _) in SPLITS.items()}
    try:
        saved = json.loads(index.read_bytes())
        hashes = saved['archives']
        if (
            saved['inputs'] != key
            or not isinstance(hashes, dict)
            or hashes.keys() != expected.keys()
        ):
            return None
        available = interfaces.copy()
        for filename, name in expected.items():
            path = directory / filename
            if not path.is_file() or digest(path) != hashes[filename]:
                return None
            record = tpkg_index.archive_manifest(path)
            tpkg_index.validate_record(record)
            if record['name'] != name:
                return None
            tpkg_abi.validate(record['interfaces'])
            available[name] = record['interfaces']
        providers = tpkg_abi.providers(available)
        for name in SPLITS:
            if tpkg_abi.incompatibility(available[name], available, providers):
                return None
        return hashes
    except (KeyError, TypeError, ValueError):
        # An interrupted or obsolete index is never evidence of a usable build.
        return None


def archives(base, work, rg, sdk, packages):
    # Keep optional native builds when only unrelated applications, kernel
    # internals or tests change. Always validate the archive before reuse.
    crates = sdk_crates(work)
    inputs = [
        work / 'inputs.json',
        work / 'native.stamp',
        work / 'rg.1',
        ROOT / 'ports/rust/sources.json',
        rg,
        TOOLS / 'packages.py',
        TOOLS / 'notices.py',
        ROOT / 'tools/tpkg.py',
        ROOT / 'tools/tpkg_abi.py',
        ROOT / 'tools/tpkg_image.py',
        ROOT / 'tools/port_notices.py',
        ROOT / 'tests/rust/Cargo.lock',
        ROOT / 'tests/rust/async/Cargo.lock',
        *sorted((ROOT / 'userspace/rust').glob('*/Cargo.toml')),
        *sorted((ROOT / 'userspace/rust').glob('*/src/*.rs')),
    ]
    # Publish the same receipts that the regular resolver consumes. It can
    # then restore a single tool, validate its dynamic imports, or export a
    # complete image lock without invoking a Rust compiler.
    catalog = ports.Ports(base, sdk)
    snapshot = catalog.sdk_inputs()
    requests = {name: catalog.request(name, snapshot) for name in SPLITS}
    key = tpkg.key(
        dict(inputs=[digest(p) for p in inputs], requests=[r.selection for r in requests.values()])
    )
    directory = base / 'packages'
    interfaces = dependencies(sdk, packages)
    saved = cached_archives(directory, key, interfaces)
    if saved:
        print('Reusing verified Rust packages:', directory, flush=True)
        return saved
    external = {dep for r in requests.values() for dep in r.roots if dep not in SPLITS}
    providers = {name: tpkg_index.workspace_manifest(packages / name) for name in external}
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        staging = Path(tmp) / 'packages'
        staging.mkdir()
        hashes = {}
        records = providers.copy()
        for name, (version, deps) in SPLITS.items():
            request = requests[name]
            build = catalog.exact_build(request, snapshot, [records[d] for d in request.roots])
            archive = staging / f'{name}-{version}.tpkg'
            with tempfile.TemporaryDirectory(dir=tmp) as temp:
                tree = Path(temp) / 'payload'
                install(tree, work, rg, name, crates)
                record = tpkg_image.system_manifest(
                    name,
                    version,
                    snapshot['target'],
                    deps,
                    source=request.source.spec,
                    source_key=request.source.key,
                    request_key=tpkg.key(request.selection),
                    selection_key=build.selection_key,
                    build_key=build.key,
                    sdk=snapshot['exact'],
                    profile=request.selection['profile'],
                    patches=[],
                    dependency_payloads=build.payloads,
                    build_inputs={},
                    build_dependencies=[],
                    rust_inputs=json.loads((work / 'inputs.json').read_bytes()),
                )
                record['files'] = ports.inventory(tree)
                images = tpkg_abi.scan(tree, record['files'])
                interfaces[name] = record['interfaces'] = tpkg_abi.public_interface(images)
                tpkg_abi.bind(name, images, interfaces, record['runtime_dependencies'])
                tpkg_abi.validate(interfaces[name])
                tpkg.pack(archive, record, tree)
                tpkg.unpack(archive, Path(temp), lambda m: m == record, ports.inventory)
                hashes[archive.name] = digest(archive)
                records[name] = record
                print('Verified', archive.name, flush=True)
        # Providers outside this bundle were already resolved by rust-deps.
        tpkg.check_versions(
            {name: tpkg.identity(r) if name in external else r for name, r in records.items()}
        )
        (staging / 'index.json').write_bytes(tpkg.json_bytes(dict(inputs=key, archives=hashes)))
        publish(staging, directory)
        return hashes


def assemble(base, work, sdk, packages, rg, action):
    paths = archives(base, work, rg, sdk, packages)
    if action == 'packages':
        # Keep a complete copy outside the disposable build directory. A
        # future demo can restore it even after the bootstrap tree is gone.
        cache = tpkg.Cache(DEFAULT_CACHE)
        for filename, checksum in paths.items():
            archive = base / 'packages' / filename
            cache.retain(tpkg_index.archive_manifest(archive), archive, checksum)
        return
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        tree = Path(tmp) / 'native'
        shutil.copytree(sdk / 'sysroot/usr', tree / 'usr', symlinks=True)
        merge_packages(
            tree, packages, (*CROSS_LIBS, *CARGO_LIBS, *NATIVE_LIBS, 'make', 'tar', 'sed')
        )
        for directory, _, _ in os.walk(tree):
            Path(directory).chmod(0o755)
        for filename in paths:
            with tempfile.TemporaryDirectory(dir=tmp) as temp:
                manifest = tpkg.unpack(
                    base / 'packages' / filename,
                    Path(temp),
                    lambda m: m['name'] in SPLITS,
                    ports.inventory,
                )
                ports.merge(
                    Path(temp) / 'root',
                    tree,
                    owner=manifest['name'],
                    expected_files=manifest['files'],
                )
        if action == 'selfhost':
            selfhost.stage(work, tree / 'usr/share/rust-compiler.tar')
        elif action == 'native':
            selfhost.application(base, work, tree / 'usr/share/ripgrep-src.tar')
        publish(tree, base / 'native')
