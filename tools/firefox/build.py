#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Cross-build an unofficial Firefox ESR against one selected native SDK.

The toolchain and the private, patched vendor directory are prepared before
running Mozilla configure. Target programs never run as host build helpers.
"""

from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
from zipfile import ZipFile

import crates
import layout

TARGET = 'x86_64-unknown-tunix'
HOST = 'x86_64-unknown-linux-gnu'
EXTENSION = 'uBlock0@raymondhill.net'


def query(*args):
    return subprocess.check_output(args, text=True).strip()


def compiler(directory, cross, sysroot, feedback):
    """Translate Unix driver switches without leaking them into host builds.

    GNU GCC supplies the target's baseline, CET, PIE and native interpreter.
    Use an origin-relative runpath for private NSS and Gecko dependencies.
    """
    if query(cross, '-dumpmachine') != TARGET:
        raise ValueError('Firefox requires the Tunix GNU cross toolchain')
    wrapper = directory / cross.name
    wrapper.write_text(
        '#!/bin/bash\nset -eu\nargs=()\nlink=yes\nprevious=\n'
        'profile=(' + shlex.join(feedback.get('flags', [])) + ')\n'
        'runtime=(' + shlex.join(feedback.get('link', [])) + ')\n'
        'for flag in "$@"; do\n'
        '  case "$flag" in\n'
        '    -pthread) flag=-D_REENTRANT ;;\n'
        '    -rdynamic) flag=-Wl,--export-dynamic ;;\n'
        '    -lpthread|-ldl|-lrt) flag=-lc ;;\n'
        '    -E|-c|-S|-M|-MM|-r|-Wl,-r|-fsyntax-only) link=no ;;\n'
        '    /*) if [[ ${#profile[@]} != 0 && $previous == -o ]]; then flag=$(realpath -m --relative-to=. "$flag"); fi ;;\n'
        '  esac\n'
        '  args+=("$flag"); previous=$flag\n'
        'done\n'
        'if [[ $link == yes ]]; then args+=("${runtime[@]}" ' + shlex.quote('-Wl,--enable-new-dtags,-rpath,$ORIGIN') + '); fi\n'
        'exec ' + shlex.join([str(cross), '-D_GNU_SOURCE', '--sysroot=' + str(sysroot)]) +
        ' "${args[@]}" "${profile[@]}"\n'
    )
    wrapper.chmod(0o755)
    return wrapper


def environment(work, sdk, cc, rust, cargo):
    sysroot = sdk / 'sysroot'
    tools = work / 'tools'
    tools.mkdir(exist_ok=True)
    cxx = cc.with_name(TARGET + '-g++')
    metadata = json.loads((sdk / 'sdk.json').read_bytes())
    for binary in (cc, cxx):
        compiler(tools, binary, sysroot, metadata.get('feedback', {}))
    headers = cc.parent.parent / TARGET / 'include/c++' / query(cc, '-dumpfullversion')
    if not (headers / TARGET / 'bits/c++config.h').is_file():
        raise ValueError('missing cross libstdc++ headers')
    llvm = Path(query('llvm-config-22', '--libdir'))
    # The runtime-only package supplies the versioned shared library. Mozilla
    # searches for the unversioned development link by basename.
    clang = next((p for p in (llvm / 'libclang.so', llvm / 'libclang-22.so.1',
                               llvm / 'libclang.so.1') if p.is_file()), None)
    if not clang:
        raise FileNotFoundError('libclang for llvm-config-22')
    symlink = tools / 'libclang.so'
    if not symlink.is_symlink():
        symlink.symlink_to(clang)
    autoconf = Path(shutil.which('autoconf2.13')).resolve()
    macros = autoconf.parent.parent / 'share/autoconf2.13'
    if macros.is_dir():
        os.environ['AC_MACRODIR'] = str(macros)

    # Native Rust build scripts and the configure probes must use host tools.
    # Put real cross binutils ahead of the SDK's gcc-compatible wrapper names.
    for key in ('AR', 'AS', 'LD', 'NM', 'STRIP', 'RANLIB', 'CC_FOR_BUILD', 'HOSTCC',
                'PKG_CONFIG', 'PKG_CONFIG_PATH', 'CFLAGS', 'CPPFLAGS', 'LDFLAGS',
                'CXXFLAGS', 'RUSTFLAGS', 'CONFIG_SITE', 'MAKELEVEL', 'MAKEFLAGS',
                'MFLAGS', 'MAKEOVERRIDES', 'DESTDIR'):
        os.environ.pop(key, None)
    # Scope GCC's plugin to target archives. Mozilla's Rust compiler and
    # WASI SDK are independent build domains, with their own object formats.
    if '-flto' in metadata['flags']:
        for tool in ('ar', 'nm', 'ranlib'):
            os.environ[tool.upper()] = str(cc.with_name(TARGET + '-gcc-' + tool))
    epoch = int(os.environ['SOURCE_DATE_EPOCH'])
    build_id = datetime.fromtimestamp(epoch, timezone.utc).strftime('%Y%m%d%H%M%S')
    paths = [tools, cc.parent, llvm.parent / 'bin', os.environ['PATH']]
    bindgen = ['-D__tunix__=1', '-D_GNU_SOURCE', '-D_GLIBCXX_USE_C99_STDIO=1',
               '-nostdinc++']
    for path in (headers, headers / TARGET, headers / 'backward'):
        bindgen.extend(['-isystem', str(path)])
    bindgen.extend(['--sysroot=' + str(sysroot), '-isystem', str(sysroot / 'usr/include')])
    os.environ.update(
        PATH=os.pathsep.join(map(str, paths)), LC_ALL='C.UTF-8', MOZ_NOSPAM='1',
        MOZ_BUILD_DATE=build_id, AUTOCONF=str(autoconf), MOZCONFIG='/dev/null', MOZBUILD_STATE_PATH=str(work / 'state'),
        CC=cc.name, CXX=cxx.name, HOST_CC='gcc', HOST_CXX='g++',
        CXXFLAGS='-D_GLIBCXX_USE_C99_STDIO=1', LIBCLANG_PATH=str(llvm),
        BINDGEN_CFLAGS=shlex.join(bindgen), CARGO_HOME=str(work / 'cargo'),
        CARGO_NET_OFFLINE='true', CARGO=str(cargo),
        RUSTC=str(rust / 'bootstrap' / HOST / 'stage1/bin/rustc'),
        PKG_CONFIG_SYSROOT_DIR=str(sysroot),
        PKG_CONFIG_LIBDIR=str(sysroot / 'usr/lib/pkgconfig'),
    )


def prepare_rlbox(source, work):
    """Build Mozilla's sandboxed libraries with a separate, pinned toolchain.

    The host WASI compiler emits wasm32 objects. Mozilla translates the
    linked module back to C for the Tunix compiler. Neither the host SDK
    nor a general-purpose Wasm runtime is installed in the guest.
    """
    destination = work / 'wasi'
    destination.mkdir()
    with tarfile.open(source / 'build/tunix-wasi-sdk.tar.gz') as archive:
        archive.extractall(destination, filter='data')
    sdk, = destination.iterdir()
    os.environ.update(WASM_CC=str(sdk / 'bin/clang'), WASM_CXX=str(sdk / 'bin/clang++'),
                      WASI_SYSROOT=str(sdk / 'share/wasi-sysroot'))


def build(source, obj, jobs, options):
    obj.mkdir(exist_ok=True)
    os.environ['MOZ_OBJDIR'] = str(obj)
    flags = ['--target=' + TARGET, '--disable-bootstrap', '--disable-debug',
             '--disable-debug-symbols', '--enable-optimize=-O' + str(options['level']), '--disable-tests',
             '--enable-jit', '--disable-wasm-jspi', '--enable-portable-baseline-interp',
             '--disable-warnings-as-errors', '--disable-jemalloc',
             '--enable-default-toolkit=cairo-gtk3-wayland-only',
             '--with-libclang-path=' + str(obj.parent / 'tools'),
             '--enable-js-shell', '--enable-update-channel=esr', '--disable-updater',
             '--disable-crashreporter', '--disable-webrtc',
             '--enable-audio-backends=tunix']
    # Use Mozilla's per-target exclusions (including assembly) and let
    # configure derive the final GCC link job count from the selected jobs.
    if options['lto'] == 'full':
        flags.append('--enable-lto=full')
    subprocess.run([source / 'configure', *flags], cwd=obj, check=True)
    config = json.loads((obj / 'config.status.json').read_bytes())['defines']
    # Compile both JS backends. Process policy selects one at startup.
    # JSPI would switch stacks without switching the CET shadow stack.
    for define in ('XP_TUNIX', 'JS_CODEGEN_X64', 'ENABLE_PORTABLE_BASELINE_INTERP'):
        if config.get(define) != '1':
            raise ValueError('missing SpiderMonkey build option ' + define)
    for define in ('ENABLE_PORTABLE_BASELINE_INTERP_FORCE', 'ENABLE_WASM_JSPI'):
        if define in config:
            raise ValueError('incompatible SpiderMonkey build option ' + define)
    for library in ('GRAPHITE', 'OGG', 'HUNSPELL', 'EXPAT', 'WOFF2', 'SOUNDTOUCH'):
        if config.get('MOZ_WASM_SANDBOXING_' + library) != '1':
            raise ValueError('missing RLBox isolation for ' + library)
    subprocess.run(['make', jobs], cwd=obj, check=True)
    subprocess.run(['make', jobs, 'stage-package'], cwd=obj, check=True)


def distribute(runtime, recipe, xpi):
    """Install the untouched AMO-signed MV2 add-on via Mozilla distribution.

    Firefox handles signature verification, profile copies, removal and
    updates. No profile templates or hand-written extensions.json files.
    """
    with ZipFile(xpi) as archive:
        manifest = json.loads(archive.read('manifest.json'))
        if (manifest['browser_specific_settings']['gecko']['id'] != EXTENSION or
                manifest['manifest_version'] != 2):
            raise ValueError('expected full uBlock Origin')
    addons = runtime / 'distribution/extensions'
    addons.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(xpi, addons / f'{EXTENSION}.xpi')
    shutil.copyfile(recipe / 'policies.json', runtime / 'distribution/policies.json')
    defaults = runtime / 'browser/defaults/preferences'
    defaults.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(recipe / 'tunix.js', defaults / 'tunix.js')


def install(source, obj, recipe, sdk, dest):
    runtime = dest / layout.RUNTIME
    shutil.copytree(obj / 'dist/firefox', runtime, symlinks=True)
    # The OS upgrades the entire application with tpkg. Never ship a detached
    # telemetry sender or tools probing Linux-only video decoding backends.
    for name in ('pingsender', 'vaapitest', 'vulkantest'):
        (runtime / name).unlink(missing_ok=True)
    xpi, = (source / 'browser/extensions').glob('ublock_origin-*.xpi')
    distribute(runtime, recipe, xpi)
    layout.view(dest, sdk / 'sysroot')

    # Keep the profile management tool beside the private version of NSS
    # it requires. The JS shell and test headers are separate -tests files.
    # Tunix does not support downloadable media plugins.
    shutil.rmtree(runtime / 'gmp-clearkey', ignore_errors=False)
    test_runtime = dest / 'usr/lib/firefox-esr-tests'
    test_runtime.mkdir()
    for name, directory in (('certutil', runtime), ('js', test_runtime)):
        shutil.copy(obj / 'dist/bin' / name, directory / name)
        subprocess.run([TARGET + '-strip', '--strip-unneeded', directory / name], check=True)
    # The combined Gecko build links the shell against private NSPR. Keep
    # the test package's small $ORIGIN closure self-contained. No browser
    # libraries become global providers, or visible through the worker view.
    pending = [test_runtime / 'js']
    while pending:
        for library in layout.needed(pending.pop()):
            if '/' in library:
                raise ValueError('invalid test library name: ' + library)
            target = test_runtime / library
            if (runtime / library).is_file() and not target.exists():
                shutil.copy(runtime / library, target)
                pending.append(target)
    for name in ('nss', 'nspr'):
        shutil.copytree(obj / 'dist/include' / name,
                        dest / 'usr/share/firefox-esr-tests/include' / name)

    bindir = dest / 'usr/bin'
    bindir.mkdir(parents=True)
    shutil.copy(recipe / 'firefox', bindir / 'firefox-esr')
    (bindir / 'firefox').symlink_to('firefox-esr')
    apps = dest / 'usr/share/applications'
    apps.mkdir(parents=True)
    shutil.copyfile(recipe / 'firefox.desktop', apps / 'firefox-esr.desktop')
    for icon in (runtime / 'browser/chrome/icons/default').glob('default*.png'):
        size = int(icon.stem.removeprefix('default'))
        icons = dest / 'usr/share/icons/hicolor' / f'{size}x{size}' / 'apps'
        icons.mkdir(parents=True)
        shutil.copyfile(icon, icons / 'firefox-esr.png')

    licenses = dest / 'usr/share/licenses/firefox-esr'
    licenses.mkdir(parents=True)
    shutil.copyfile(source / 'toolkit/content/license.html', licenses / 'license.html')
    shutil.copyfile(source / 'build/tunix-llvm-LICENSE', licenses / 'llvm-LICENSE')
    with tarfile.open(source / 'build/tunix-wasi-libc.tar.gz') as archive:
        for entry in archive:
            path = Path(entry.name)
            if entry.isfile() and (path.name.startswith('LICENSE') or
                                   path.name in ('COPYRIGHT', 'COPYING')):
                target = licenses / ('wasi-libc-' + '-'.join(path.parts[1:]))
                target.write_bytes(archive.extractfile(entry).read())
    with ZipFile(xpi) as archive:
        # Preserve all the upstream notices, including fonts and filter lists.
        for name in archive.namelist():
            if re.fullmatch(r'(UN)?LICENSE([.]\w+)?', Path(name).name, re.I):
                (licenses / ('ublock-' + name.replace('/', '-'))).write_bytes(archive.read(name))


def main(source, recipe, sdk, cc, rust, cargo, dest):
    work = Path.cwd()
    jobs = re.search(r'(?:^| )-j(\d+)', os.environ.get('MAKEFLAGS', ''))
    metadata = json.loads((sdk / 'sdk.json').read_bytes())
    if metadata['target'] != TARGET:
        raise ValueError('incompatible target SDK')
    environment(work, sdk, cc, rust, cargo)
    tree = work / 'src'
    shutil.copytree(source, tree, symlinks=True)
    shutil.copytree(recipe / 'overlay', tree, dirs_exist_ok=True)
    crates.prepare(tree, sdk / 'sysroot')
    prepare_rlbox(tree, work)
    options = metadata.get('optimization', dict(level=2,
                            lto='full' if '-flto' in metadata['flags'] else 'off'))
    build(tree, work / 'obj', '-j' + (jobs[1] if jobs else '1'), options)
    install(tree, work / 'obj', recipe, sdk, dest)


if __name__ == '__main__':
    main(*map(Path, sys.argv[1:]))
