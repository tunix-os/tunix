#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Stage a Linux runtime without executing a program from the target tree."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

if __package__:
    from .archives import pinned
else:
    from archives import pinned

# Pure Python pip runs from a read-only zip. Only installed wheels listed
# separately in the executable catalog can supply native extension code.
PIP = "https://files.pythonhosted.org/packages/29/a2/d40fb2460e883eca5199c62cfc2463fd261f760556ae6290f88488c362c0/pip-25.1.1-py3-none-any.whl"
PIP_SHA = "2913a38a2abf4ea6b64ab507bd9e967f3b53dc1ede74b01b0931e1ce548751af"

PREFIX = Path('linux')  # Relative to the Tunix root, matching TU_LINUX_RUNTIME.
INTERPRETER = '/lib64/ld-linux-x86-64.so.2'
MULTIARCH = Path('/usr/lib/x86_64-linux-gnu')
PYTHON = 'python3.13'
COMMANDS = ('echo', 'cat', 'ls', 'uname', 'sha256sum', 'grep', 'bash', 'git', 'sleep')


def image_record(image, role):
    return dict(
        role=role,
        **{
            key: image[key]
            for key in ('interpreter', 'links', 'sha256', 'shstk', 'x86_feature_1', 'isa_needed')
        },
    )


def check(qualifier, inputs, search):
    command = [str(qualifier), 'check', '--json']
    for directory in search:
        command.extend(('-L', str(directory)))
    result = subprocess.run([*command, *inputs], check=False, stdout=subprocess.PIPE)
    if result.returncode not in (0, 1):
        raise ValueError('invalid Linux runtime')
    report = json.loads(result.stdout)
    if report['problems']:
        raise ValueError('\n'.join(report['problems']))
    return report


def install(root, name, original, executable=False):
    destination = root / name.lstrip('/')
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(original, destination)
    destination.chmod(0o755 if executable else 0o644)
    return destination


def stage(root, qualifier, obj, python, desktop, render):
    # Index the explicit entry points and modules first. Resolve only their
    # versioned dependency closure. Do not consult ld.so.cache or use ldd.
    origins = {}

    def add(name, path, kind, strip=False):
        file = install(root, name, path, kind != 'dso')
        if strip:
            subprocess.run(['strip', '--strip-debug', file], check=True)
        origins[name] = dict(source=str(path), kind=kind)
        return file

    for name, source in (
        (INTERPRETER, 'elf/ld.so'),
        ('/lib/libc.so.6', 'libc.so'),
        ('/lib/libm.so.6', 'math/libm.so'),
        ('/lib/libpthread.so.0', 'nptl/libpthread.so'),
        ('/lib/libdl.so.2', 'dlfcn/libdl.so'),
        ('/lib/librt.so.1', 'rt/librt.so'),
    ):
        add(name, obj / source, 'interp' if name == INTERPRETER else 'dso', strip=True)
    add('/lib/libnss_tunix.so.2', obj.parents[1] / 'libnss_tunix.so.2', 'dso')
    add('/lib/libtunix-transport.so.1', obj.parents[1] / 'libtunix-transport.so.1', 'dso')
    for name in COMMANDS:
        add('/usr/bin/' + name, Path('/usr/bin') / name, 'exec')
    # system(3) and Python shell=True use this name regardless of PATH.
    add('/bin/sh', Path('/usr/bin/dash'), 'exec')
    add('/usr/bin/' + PYTHON, python, 'exec')
    stdlib = python.parent.parent / 'lib' / PYTHON
    for source in sorted(stdlib.rglob('*')):
        relative = source.relative_to(stdlib)
        if (
            not source.is_file()
            or '__pycache__' in relative.parts
            or relative.parts[0] in ('test', 'tests', 'site-packages', 'dist-packages')
            or source.suffix in ('.a', '.pyc')
            or relative.parts[0].startswith('config-')
        ):
            continue
        name = '/usr/lib/' + PYTHON + '/' + str(relative)
        if source.suffix == '.so':
            if 'test' not in source.name and not source.name.startswith('xx'):
                add(name, source, 'dso')
        else:
            install(root, name, source)
    pip = obj.parents[1] / 'downloads' / Path(PIP).name
    pinned(pip, PIP, PIP_SHA)
    install(root, '/usr/share/python-wheels/' + pip.name, pip)
    site = root / 'usr/lib/python3/dist-packages'
    site.mkdir(parents=True, exist_ok=True)
    (site / 'pip.pth').write_text('/usr/share/python-wheels/' + pip.name + '\n')
    rebuilt = obj.parents[1] / 'markupsafe'
    for source in sorted(rebuilt.iterdir()):
        name = '/usr/lib/python3/dist-packages/markupsafe/' + source.name
        if source.name == '_speedups.cpython-313-x86_64-linux-gnu.so':
            add(name, source, 'dso')
        elif source.name in ('__init__.py', '_native.py', 'py.typed', '_speedups.pyi'):
            install(root, name, source)
    # These providers are frequently loaded by name instead of DT_NEEDED.
    for lib in ('libgcc_s.so.1', 'libstdc++.so.6'):
        add('/lib/' + lib, MULTIARCH / lib, 'dso')

    def resolve(search):
        report = check(qualifier, [root / n[1:] for n in origins], [root / 'lib', *search])
        for item in report['objects']:
            source = Path(item['path'])
            if not source.is_relative_to(root):
                if source.parent not in search:
                    raise ValueError(f'unexpected library: {source}')
                add('/lib/' + source.name, source, 'dso')

    resolve([MULTIARCH])
    if desktop:
        work = obj.parents[1]
        directory = work / 'linux-gui/usr/lib/x86_64-linux-gnu'
        base = set(origins)
        for app in ('lx-window', 'lx-gtk', 'lx-qt'):
            add('/usr/bin/' + app, work / app, 'exec')
        for app in ('dbus-send', 'gtk-query-settings'):
            add('/usr/bin/' + app, Path('/usr/bin') / app, 'exec')
        for plugin in (
            'qt6/plugins/platforms/libqwayland.so',
            'qt6/plugins/wayland-decoration-client/libbradient.so',
            'qt6/plugins/wayland-shell-integration/libxdg-shell.so',
        ):
            add('/usr/lib/' + plugin, directory / plugin, 'dso')
        search = [directory, MULTIARCH]
        if render:
            for app in ('lx-egl', 'lx-window-egl'):
                add('/usr/bin/' + app, work / app, 'exec')
            # EGL clients can load the legacy desktop entry points by name.
            # Use the same dispatch table as the linked libOpenGL.so.0.
            render_lib = work / 'linux-render/lib'
            add('/lib/libGL.so.1', render_lib / 'libGL.so.1', 'dso')
            search.insert(0, render_lib)
        resolve(search)
        for item in origins.keys() - base:
            origins[item]['desktop'] = True
        font = Path('/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf')
        install(root, '/usr/share/fonts/DejaVuSans.ttf', font)
        # The clients compile a fallback keymap before the first seat event.
        # Keep xkb aliases and cursor names usable without host symlink targets.
        for directory, source in [
            ('X11/xkb', 'X11/xkb'),
            ('icons/default/cursors', 'icons/DMZ-White/cursors'),
        ]:
            shutil.copytree(Path('/usr/share') / source, root / 'usr/share' / directory)
        (root / 'etc/fonts').mkdir(parents=True)
        (root / 'etc/fonts/fonts.conf').write_text(
            '<?xml version="1.0"?>\n<fontconfig><dir>/usr/share/fonts</dir>'
            '<cachedir>/work/.cache/fontconfig</cachedir></fontconfig>\n'
        )
    # Explicit PTY workers inherit a known TERM, never the native search path.
    for name in ('d/dumb', 'v/vt100', 'x/xterm', 'x/xterm-256color'):
        entry = Path('/usr/share/terminfo') / name
        install(root, str(entry), entry)
    # The login's locale archive is not part of the Linux ABI.
    for path in sorted(Path('/usr/lib/locale/C.utf8').rglob('*')):
        if path.is_file():
            install(root, str(path.relative_to('/usr')), path)
    # Recheck the resulting bytes without the host search path.
    report = check(qualifier, [root / n[1:] for n in origins], [])
    for item in report['objects']:
        name = '/' + str(Path(item.pop('path')).relative_to(root))
        origin = origins[name]
        role = {'exec': 'program', 'interp': 'interpreter', 'dso': 'library'}[origin['kind']]
        if role not in item['roles']:
            raise ValueError(f'{name}: incompatible {role} role')
        origin.update(item)
    manifests = root / 'etc/linux-run.d'
    manifests.mkdir(parents=True)
    catalog = ''.join(
        f"{r['kind']} {n}\n" for n, r in sorted(origins.items()) if r['kind'] != 'interp'
    )
    (manifests / 'runtime.list').write_text(catalog)
    for name in ('input', 'work', 'tmp', 'dev', 'proc', 'sys', 'run', 'home', 'etc'):
        (root / name).mkdir(exist_ok=True)
    (root / 'proc/self').mkdir()
    (root / 'proc/sys/kernel').mkdir(parents=True)
    (root / 'proc/sys/kernel/ostype').write_text('Linux\n')
    (root / 'run/compat/proc').mkdir(parents=True)
    for node in ('cpuinfo', 'meminfo', 'uptime', 'stat'):
        (root / 'proc' / node).symlink_to('../run/compat/proc/' + node)
    (root / 'etc/hosts').write_text('127.0.0.1 localhost\n::1 localhost\n')
    (root / 'etc/nsswitch.conf').write_text('hosts: tunix\n')
    return dict(version=1, checker=report['checker'], images=origins)


def tree_digest(root, images, prepare=False):
    """Include data, catalogs, links and modes as well as executable files."""
    state = hashlib.sha256(b'Tunix Linux runtime v1\0')
    pending = set(images)
    for path in sorted(root.rglob('*')):
        name = '/' + str(path.relative_to(root))
        entry = images.get(name)
        if path.is_symlink():
            identity = ['link', os.readlink(path)]
        elif path.is_dir():
            identity = ['directory']
        elif path.is_file():
            with path.open('rb') as stream:
                checksum = hashlib.file_digest(stream, 'sha256').hexdigest()
            if entry:
                if checksum != entry['sha256']:
                    raise ValueError('changed Linux executable image: ' + name)
                pending.remove(name)
            identity = ['file', checksum]
        else:
            raise ValueError('invalid runtime entry: ' + name)
        if prepare and identity[0] != 'link':
            path.chmod(0o755 if path.is_dir() or (entry and entry['kind'] != 'dso') else 0o644)
        state.update(json.dumps([name, identity, path.lstat().st_mode]).encode() + b'\0')
    if pending:
        raise ValueError('missing Linux image: ' + min(pending))
    return state.hexdigest()


def verify(root):
    report = json.loads((root.parent / 'runtime.json').read_text())
    if report['version'] != 1 or report.get('tree') != tree_digest(root, report['images']):
        raise ValueError('runtime tree changed after qualification')
    return report


def publish(directory, destination, index=None):
    """Replace only a fully prepared tree. Restore the prior tree on error."""
    previous = directory.parent / 'previous'
    if destination.exists():
        destination.rename(previous)
    try:
        directory.rename(destination)
        if index:
            index.replace(destination.parent / index.name)
    except BaseException:
        if not directory.exists():
            destination.rename(directory)
        if previous.exists():
            previous.rename(destination)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qualifier', type=Path, required=True)
    parser.add_argument('--obj', type=Path, required=True)
    parser.add_argument('--python', type=Path, required=True)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--desktop', action='store_true', help='stage the Linux desktop clients')
    parser.add_argument('--render', action='store_true', help='use Tunix Mesa on the Linux ABI')
    parser.add_argument('--wheels', action='store_true', help='stage the pinned test candidates')
    args = parser.parse_args()
    args.build.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.build) as tmp:
        root = Path(tmp) / 'root'
        report = stage(
            root, args.qualifier, args.obj, args.python, args.desktop or args.render, args.render
        )
        if args.wheels:
            from qualification import stage_candidates

            report['qualification'] = stage_candidates(root, args.build, args.qualifier, report)
        root.chmod(0o755)
        report['tree'] = tree_digest(root, report['images'], prepare=True)
        index = root.parent / 'runtime.json'
        index.write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
        live = args.build / 'root'
        publish(root, live, index)
    count = sum(image['shstk'] == 'declared' for image in report['images'].values())
    print(
        f"Linux runtime: {count} declared images and {len(report['images']) - count} candidates in {live}"
    )


if __name__ == '__main__':
    main()
