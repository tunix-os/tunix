#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Cross-build the Khronos GL CTS into a disposable root. No guest binary runs on the host."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

TOOLS = Path(__file__).resolve().parents[1]
TESTS = TOOLS.parent / 'tests/virgl-cts'
sys.path.insert(0, str(TOOLS))
from port_sources import fetch_file
from ports import digest, merge, write_cross_frontend


def prepare(work, cache):
    """Pin upstream opengl-cts-4.6.8.1 together with its non-Vulkan dependencies."""
    source = work / 'source'
    if source.is_dir():
        return source
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        tree = Path(tmp) / 'source'
        for name, repo, rev, sha in map(str.split, (TESTS / 'sources.txt').read_text().splitlines()):
            archive = cache / (rev + '.tar.gz')
            fetch_file(f'https://codeload.github.com/{repo}/tar.gz/{rev}', archive, sha)
            with tempfile.TemporaryDirectory(dir=tmp) as part:
                with tarfile.open(archive) as tar:
                    tar.extractall(part, filter='data')
                src, = Path(part).iterdir()
                dest = tree if name == '.' else tree / 'external' / name / 'src'
                dest.parent.mkdir(parents=True, exist_ok=True)
                src.rename(dest)
        png = tree / 'external/libpng/src'
        shutil.copyfile(png / 'scripts/pnglibconf.h.prebuilt', png / 'pnglibconf.h')
        subprocess.run(['patch', '-p1', '--batch', '--fuzz=0', '-i', TESTS / 'surfaceless.patch'],
                       cwd=tree, check=True)
        tree.rename(source)
    return source


def compile_cts(base, prefix, jobs, cache):
    # A binary-only stage creates no per-port compiler workspaces. Construct
    # the CTS sysroot from the public SDK and explicitly requested packages.
    sdk = base / 'sdk'
    staged = base / 'ports-root'
    metadata = (sdk / 'sdk.json').read_bytes()
    key = hashlib.sha256(metadata)
    for include in (sdk / 'sysroot/usr/include', staged / 'usr/include'):
        key.update(digest(include).encode())
    for file in (TESTS / 'sources.txt', TESTS / 'surfaceless.patch', Path(__file__)):
        key.update(file.read_bytes())
    work = base / ('cts-' + key.hexdigest()[:16])
    work.mkdir(exist_ok=True)
    tree = prepare(work, cache)
    obj = work / 'obj'
    root = work / 'sysroot'
    # Refresh libraries without causing a full CTS rebuild for every
    # implementation-only Gallium change. Preserve installed header mtimes.
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        view = Path(tmp) / 'sysroot'
        shutil.copytree(sdk / 'sysroot', view, symlinks=True)
        merge(staged, view)
        if root.exists():
            shutil.rmtree(root)
        view.rename(root)
    env = dict(os.environ, PKG_CONFIG_SYSROOT_DIR=str(root),
               PKG_CONFIG_LIBDIR=str(root / 'usr/lib/pkgconfig'),
               PKG_CONFIG_PATH='', PATH=str(prefix / 'bin') + os.pathsep + os.environ['PATH'])

    def compiler(name):
        cc = prefix / 'bin' / f'x86_64-unknown-tunix-{name}'
        return write_cross_frontend(work / name, str(cc))

    # CMake's Linux target selects POSIX build logic. All headers, objects and
    # libraries come from the Tunix SDK or cross toolchain. Use runtime SONAMEs.
    arch = ' '.join(flag for flag in json.loads(metadata)['flags'] if flag.startswith('-m'))
    cmake = work / 'tunix.cmake'
    cmake.write_text(f'''set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER "{compiler('gcc')}")
set(CMAKE_CXX_COMPILER "{compiler('g++')}")
set(CMAKE_SYSROOT "{root}")
set(CMAKE_C_FLAGS_INIT "{arch} -fcf-protection=full -fPIE")
set(CMAKE_CXX_FLAGS_INIT "{arch} -fcf-protection=full -fPIE -D_GLIBCXX_USE_C99_STDIO=1")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-pie -Wl,-z,shstk")
set(CMAKE_SKIP_RPATH TRUE)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
''')
    targets = ['deqp-gles3', 'deqp-gles31', 'glcts']
    subprocess.run(['cmake', '-G', 'Ninja', '-S', tree, '-B', obj, '-DDEQP_TARGET=surfaceless',
                    '-DSPIRV_ALLOW_TIMERS=OFF', '-DDEQP_DISABLE_VK_VIDEO_TESTS=ON',
                    '-DCMAKE_TOOLCHAIN_FILE=' + str(cmake), '-DSELECTED_BUILD_TARGETS=' + ' '.join(targets),
                    '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_POLICY_VERSION_MINIMUM=3.5'], env=env, check=True)
    subprocess.run(['ninja', '-j', str(jobs), '-C', obj, *targets], env=env, check=True)
    return obj


def stage(base, obj, groups):
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        overlay = Path(tmp) / 'root'
        shutil.copytree(base / 'ports-root', overlay, symlinks=True)
        dest = overlay / 'usr/cts'
        dest.mkdir()
        for suite in ('gles3', 'gles31'):
            directory = obj / 'modules' / suite
            shutil.copy2(directory / ('deqp-' + suite), dest)
            shutil.copytree(directory / suite, dest / suite)
        directory = obj / 'external/openglcts/modules'
        shutil.copy2(directory / 'glcts', dest)
        # Only install runtime assets. CMake also leaves its static libraries
        # here, and the historical mustpass archives outweigh the tests.
        for data in ('gles2/data', 'gles2/shaders', 'gl_cts/data'):
            shutil.copytree(directory / data, dest / data, ignore=shutil.ignore_patterns('mustpass'))
        for api in ('gl', 'gles'):
            lists = Path('gl_cts/data/mustpass') / api / 'khronos_mustpass/main'
            (dest / lists).mkdir(parents=True)
            for path in (directory / lists).glob('*.txt'):
                shutil.copy2(path, dest / lists)
        shutil.copy2(groups, dest / 'groups.txt')
        shutil.copy2(TESTS / 'run.sh', overlay / 'usr/bin/virgl-cts')
        subprocess.run([sys.executable, '-B', TOOLS / 'root_image.py', 'reset',
                        '--image', base / 'root.img', '--programs', base / 'userspace',
                        '--shell', 'busybox', '--login', 'autologin', '--size-mb', '1024',
                        '--packages', overlay], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', type=Path)
    parser.add_argument('--gnu-prefix', type=Path, required=True)
    parser.add_argument('--cache', type=Path, required=True)
    parser.add_argument('--jobs', type=int, required=True)
    parser.add_argument('--groups', type=Path, default=TESTS / 'groups.txt')
    args = parser.parse_args()
    if args.jobs <= 0:
        parser.error('jobs must be positive')
    base = args.base.resolve()
    stage(base, compile_cts(base, args.gnu_prefix.resolve(), args.jobs, args.cache), args.groups)
