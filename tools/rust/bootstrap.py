# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build a Linux-hosted cross compiler, then use it to build native Rust tools."""

import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from bindings import generate
from sources import HOST, LLVM, PINS, ROOT, RUST, TARGET, digest, prepare, release

TOOLS = ROOT / 'tools/rust'
sys.path.insert(0, str(TOOLS.parent))
from rust_products import compiler_inputs  # noqa: E402

from ports import digest as tree_digest  # noqa: E402

CROSS_LIBS = ('libm', 'libm-dev')
CARGO_LIBS = (
    'libssl-dev',
    'libssl3t64',
    'libcurl4t64',
    'libcurl4-openssl-dev',
    'zlib1g',
    'zlib1g-dev',
)
NATIVE_LIBS = ('libstdc++6', 'libstdc++-15-dev', 'libgcc-s1', 'libgcc-15-dev', 'gcc', 'binutils')


def write_changed(path, data, mode=0o644):
    if path.is_file() and path.read_text() == data and (path.stat().st_mode & 0o777) == mode:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode='w', dir=path.parent, delete=False) as f:
        f.write(data)
    Path(f.name).chmod(mode)
    Path(f.name).replace(path)


def host_program(name, program):
    value = os.getenv(name, program)
    path = shutil.which(value)
    if not path:
        raise ValueError(f'missing host tool {value} (set {name})')
    return Path(path).absolute()


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def check_image(path):
    """Check both the ELF contract and the target interpreter before booting."""
    if 'SHSTK' not in output('readelf', '-Wn', path):
        raise ValueError(f'missing SHSTK in {path}')
    if path.suffix == '.o':
        return
    if 'DYN (' not in output('readelf', '-Wh', path):
        raise ValueError(f'expected position-independent ELF: {path}')
    program = output('readelf', '-Wl', path)
    if 'INTERP' in program and '/lib/ld-tunix.so]' not in program:
        raise ValueError(f'foreign interpreter in {path}')


def merge_packages(destination, packages, names):
    """Preserve native SONAME links. These are the same inputs used in the guest."""
    for name in names:
        root = packages / name / 'root/usr'
        if not root.is_dir():
            raise ValueError(f'missing {root}: stage the native packages first')
        subprocess.run(['cp', '-a', str(root) + '/.', destination / 'usr'], check=True)


def publish(tree, dest):
    """The caller owns a private staging directory on the same filesystem."""
    previous = tree.parent / 'previous'
    if dest.exists():
        dest.rename(previous)
    try:
        tree.rename(dest)
    except BaseException:
        if previous.exists():
            previous.rename(dest)
        raise


def refresh_sysroot(work, sdk, packages, native):
    """Update the linker's snapshot independently of the compiler ABI.

    Kernel commits or local libc fixes can change crt1 and libc without changing
    any compiler inputs. Never leave a persistent wrapper linking the old files.
    Once installed, keep the Cargo C dependencies available for cross projects.
    """
    root = work / 'sysroot'
    names = CROSS_LIBS
    if native or (root / 'usr/include/openssl').exists():
        names += CARGO_LIBS
    marker = '.tunix-inputs.json'
    missing = [name for name in names if not (packages / name / 'manifest.json').is_file()]
    if missing:
        raise ValueError(
            'missing ' + ', '.join(missing) + ' in ' + str(packages) + '; run make rust-deps'
        )
    inputs = {name: digest(packages / name / 'manifest.json') for name in names}
    inputs['sdk'] = tree_digest(sdk / 'sysroot')
    if (root / marker).is_file() and json.loads((root / marker).read_bytes()) == inputs:
        return
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        tree = Path(tmp) / 'root'
        shutil.copytree(sdk / 'sysroot', tree, symlinks=True)
        merge_packages(tree, packages, names)
        (tree / marker).write_text(json.dumps(inputs, sort_keys=True))
        publish(tree, root)


def workspace(base, sdk, packages, prefix, native):
    # Distinct compiler and std inputs must never share Cargo's artifact cache.
    # Cargo assumes a vendored release cannot change behind its version number.
    # Unrelated kernel commits, test edits and libc implementation changes do
    # not invalidate a compiler. Target ABI changes require a new profile.
    host = base / 'host/usr'
    os.environ['PATH'] = os.pathsep.join(
        [str(host / 'bin'), str(prefix / 'bin'), os.environ['PATH']]
    )
    if not (sdk / 'sysroot/usr/include/tunix.h').is_file():
        raise ValueError('stage the Tunix SDK first')
    gcc = host_program('TUNIX_RUST_CC', TARGET + '-gcc')
    if output(gcc, '-dumpmachine') != TARGET:
        raise ValueError('Rust requires the Tunix GCC cross compiler')
    rustc = host_program('RUST_HOST_RUSTC', 'rustc')
    cargo = host_program('RUST_HOST_CARGO', 'cargo')
    llvm_config = host_program('RUST_HOST_LLVM_CONFIG', 'llvm-config-21')
    llvm_version = output(llvm_config, '--version')
    if llvm_version != LLVM:
        raise ValueError(f'expected LLVM {LLVM}, got {llvm_version}')
    # The bootstrap compiler needs the previous stable release or the release
    # being built. Use the upstream distribution including its vendored crates.
    stage0 = output(rustc, '-Vv')
    if f'host: {HOST}' not in stage0 or not stage0.startswith(('rustc 1.93.', 'rustc 1.94.')):
        raise ValueError('expected Linux x86-64 rustc 1.93.x or 1.94.x for bootstrap')
    bindings = generate(sdk / 'sysroot')
    inputs = dict(
        rust=PINS['rust'],
        stage0=stage0,
        cargo=output(cargo, '-V'),
        llvm=llvm_version,
        gcc=output(gcc, '-dumpfullversion'),
        bindings=hashlib.sha256(bindings.encode()).hexdigest(),
    )
    inputs.update(compiler_inputs())
    manifest = json.dumps(inputs, indent=2, sort_keys=True) + '\n'
    key = hashlib.sha256(manifest.encode()).hexdigest()[:20]
    work = base / 'slots' / (RUST + '-' + key)
    print('Rust build directory:', work, flush=True)
    work.mkdir(exist_ok=True, parents=True)
    write_changed(work / 'inputs.json', manifest)
    if not (work / 'src').exists():
        prepare(work / 'src', release(base / 'dist', 'rust'), bindings)
    sysroot = work / 'sysroot'
    refresh_sysroot(work, sdk, packages, native)
    compiler = work / 'bootstrap' / HOST / 'stage1/bin/rustc'
    tools = work / 'bin'
    for option in ('gcc', 'g++'):
        driver = gcc.with_name(TARGET + '-' + option)
        script = (
            '#!/bin/sh\nexec ' + shlex.join([str(driver), '--sysroot=' + str(sysroot)]) + ' "$@"\n'
        )
        write_changed(tools / (TARGET + '-' + option), script, 0o755)
    os.environ['PATH'] = str(tools) + os.pathsep + os.environ['PATH']
    cc = tools / (TARGET + '-gcc')
    cxx = tools / (TARGET + '-g++')
    ar = gcc.with_name(TARGET + '-ar')
    config = f'''change-id = 148671
[build]
build = "{HOST}"
build-dir = "{work / 'bootstrap'}"
cargo = "{cargo}"
rustc = "{rustc}"
docs = false
submodules = false
vendor = true
locked-deps = true
optimized-compiler-builtins = false

[rust]
channel = "stable"
download-rustc = false
lld = false
codegen-tests = false
lto = "off"

[llvm]
download-ci-llvm = false
link-shared = true
targets = "X86"
experimental-targets = ""

[target.{HOST}]
llvm-config = "{llvm_config}"
rustflags = ['--check-cfg=cfg(target_os,values("tunix"))']

[target.{TARGET}]
rpath = false
cc = "{cc}"
cxx = "{cxx}"
linker = "{cc}"
ar = "{ar}"
ranlib = "{gcc.with_name(TARGET + '-ranlib')}"
'''
    write_changed(work / 'src/bootstrap.toml', config)
    env = dict(
        RUSTC=str(compiler),
        RUSTDOC=str(compiler.with_name('rustdoc')),
        RUST_HOST_CARGO=str(cargo),
        CARGO_NET_OFFLINE='true',
        LLVM_CONFIG=str(llvm_config),
        CARGO_TARGET_X86_64_UNKNOWN_TUNIX_LINKER=str(cc),
        CC_x86_64_unknown_tunix=str(cc),
        CXX_x86_64_unknown_tunix=str(cxx),
        AR_x86_64_unknown_tunix=str(ar),
        CXXFLAGS_x86_64_unknown_tunix='-D_GLIBCXX_USE_C99_STDIO=1',
        PKG_CONFIG_ALLOW_CROSS='1',
        PKG_CONFIG_SYSROOT_DIR_x86_64_unknown_tunix=str(sysroot),
        PKG_CONFIG_LIBDIR_x86_64_unknown_tunix=str(sysroot / 'usr/lib/pkgconfig'),
        X86_64_UNKNOWN_TUNIX_OPENSSL_DIR=str(sysroot / 'usr'),
        X86_64_UNKNOWN_TUNIX_OPENSSL_STATIC='0',
    )
    write_changed(
        work / 'cross.env', ''.join(f'export {k}={shlex.quote(v)}\n' for k, v in env.items())
    )
    return work, env


def build_cross(work, jobs):
    # Stage zero cannot know Tunix yet. x.py still verifies the pinned
    # bootstrap compiler and locked dependency graph. We check stage one below.
    src = work / 'src'
    cross = work / 'bootstrap' / HOST / 'stage1'
    config_hash = digest(src / 'bootstrap.toml')
    stamp = work / 'cross.stamp'
    if (
        not stamp.exists()
        or stamp.read_text().strip() != config_hash
        or not (cross / 'bin/rustc').is_file()
        or not (cross / 'bin/rustdoc').is_file()
        or not list((cross / 'lib/rustlib' / TARGET / 'lib').glob('libstd-*.rlib'))
    ):
        subprocess.run(
            [
                'python3',
                'x.py',
                'build',
                '--stage',
                '1',
                '-j',
                str(jobs),
                '--target',
                TARGET + ',' + HOST,
                # Separate x.py invocations can retire the other sysroot.
                'library',
                'src/tools/rustdoc',
            ],
            cwd=src,
            check=True,
            env=dict(os.environ, CARGO_NET_OFFLINE='true', BOOTSTRAP_SKIP_TARGET_SANITY='1'),
        )
        write_changed(stamp, config_hash + '\n')
    cfg = output(cross / 'bin/rustc', '--print=cfg', '--target', TARGET).splitlines()
    if 'target_os="tunix"' not in cfg or 'unix' not in cfg or 'target_os="linux"' in cfg:
        raise ValueError('invalid target identity')
    print('Qualified stage-one target:', TARGET, flush=True)


def native_toolchain(work, env, packages, jobs):
    """Only explicit native targets can build LLVM or the self-hosted tools."""
    paths = 'PATH', 'RUSTC', 'LLVM_CONFIG'
    build_env = dict(os.environ, **env)
    if not all(build_env.get(k) for k in paths):
        raise ValueError('incomplete Rust cross environment')
    # Cargo's bootstrap, including its LLVM dependency, is opt-in. A subsequent
    # invocation can reuse the toolchain without invoking CMake or a build
    # script. Key it on header inputs and library ABI revisions, not ELF bytes.
    headers = {}
    for name in CARGO_LIBS:
        meta = json.loads((packages / name / 'manifest.json').read_bytes())
        headers[name] = [
            meta.get('interfaces', {}).get('revision', 0),
            {k: v for k, v in meta['files'].items() if k.startswith('usr/include/')},
        ]
    key = hashlib.sha256(json.dumps(headers, sort_keys=True).encode()).hexdigest()
    stamp = work / 'native.stamp'
    recipe = key + digest(TOOLS / 'native.sh') + digest(work / 'cross.stamp') + '\n'
    release = Path(TARGET) / 'release'
    outputs = (
        work / 'llvm/lib/libLLVM.so',
        work / 'llvm/bin/llvm-config',
        work / 'llvm-install/usr/include/llvm/Config/llvm-config.h',
        work / 'native' / release / 'rustc-main',
        work / 'native' / release / 'librustc_driver.so',
        work / 'cargo-target' / release / 'cargo',
        *(
            work / 'tool-target' / release / name
            for name in (
                'rustdoc_tool_binary',
                'rustfmt',
                'cargo-fmt',
                'clippy-driver',
                'cargo-clippy',
            )
        ),
    )
    if stamp.is_file() and stamp.read_text() == recipe and all(p.is_file() for p in outputs):
        print('Using cached native LLVM, Rust compiler, Cargo and tools', flush=True)
        return
    for stage in ('llvm', 'native'):
        subprocess.run(['sh', TOOLS / (stage + '.sh'), work, str(jobs)], check=True, env=build_env)
    write_changed(stamp, recipe)
