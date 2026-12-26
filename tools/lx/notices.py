# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Collect source identities and self-contained notices for foreign binaries."""

import json
from pathlib import Path
import re
import subprocess
import zipfile

import port_notices
from runtime import PIP, PIP_SHA
import rebuild


def distribution(files):
    """Include the actual owner of symlink targets, not just the alternatives package."""
    paths = set()
    for name in files:
        path = Path(name)
        if path.is_relative_to('/usr'):
            paths.update((str(path), str(path.resolve(strict=True))))
    if not paths:
        return {}, []
    owners = subprocess.run(
        ['dpkg-query', '-S', *sorted(paths)], text=True, capture_output=True, check=True
    ).stdout
    packages, found = set(), set()
    for line in owners.splitlines():
        owner, _, path = line.partition(': ')
        if path in paths:
            found.add(path)
            packages.add(owner.partition(':')[0])
    if found != paths:
        raise ValueError('no package provenance for ' + str(sorted(paths - found)))
    rows = subprocess.check_output(
        ['dpkg-query', '-W', '-f=${Package} ${Version}\\n', *sorted(packages)], text=True
    )
    versions = dict(line.split() for line in rows.splitlines())
    sections = []
    for owner in sorted(packages):
        text = port_notices.read_text(Path('/usr/share/doc') / owner / 'copyright')
        sections.append(f'--- {owner} {versions[owner]} ---\n{text}')
    return versions, sections


def notices(build, name, images, info):
    extra = {
        'linux-runtime': [
            '/usr/lib/locale/C.utf8/LC_CTYPE',
            '/usr/share/terminfo/x/xterm-256color',
        ],
        'linux-python3': ['/usr/lib/python3.13/os.py'],
        'linux-desktop': [
            '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf',
            str(Path('/usr/share/X11/xkb').resolve() / 'rules/evdev'),
            '/usr/share/icons/DMZ-White/cursors/left_ptr',
        ],
    }
    versions, sections = distribution(
        [*(entry['source'] for entry in images.values()), *extra.get(name, [])]
    )
    if versions:
        info['distribution'] = versions
    if name == 'linux-runtime':
        sections.append(port_notices.project(name))
        sections.append(
            'GNU C Library 2.43, modified for Tunix Linux workers.\n'
            'Source: https://ftp.gnu.org/gnu/glibc/glibc-2.43.tar.xz\n'
            'Local changes: tools/lx/glibc in Tunix.'
        )
        for filename in ['LICENSES', 'COPYING.LIB', 'COPYINGv2']:
            sections.append(port_notices.read_text(build / 'gnu/src' / filename))
    elif name == 'linux-desktop':
        from desktop import archives, PIXBUF

        sources = dict((url, sha) for sha, url in archives())
        pixbuf = json.loads(PIXBUF.read_text())['source']
        sources[pixbuf['url']] = pixbuf['sha256']
        if '/usr/bin/lx-egl' in images:
            from render import recipe

            for port in ('mesa', 'wayland'):
                source = recipe(port)['source']
                sources[source['url']] = source['sha256']
            sections.extend(
                [
                    'Mesa with the Tunix winsys from ports/mesa/patches.',
                    port_notices.read_text(build / 'linux-render/license.mesa'),
                    port_notices.read_text(build / 'linux-render/COPYING.wayland'),
                ]
            )
        info['sources'] = sources
        gui = build / 'linux-gui'
        sections.append(port_notices.read_text(gui / 'COPYING.pixbuf'))
        for notice in sorted((gui / 'usr/share/doc').glob('*/copyright')):
            sections.append(port_notices.read_text(notice))
        sections.append(port_notices.project(name))
        sections.append(port_notices.read_text(Path('/usr/share/doc/wayland-protocols/copyright')))
    elif name == 'linux-python3-pip':
        info['sources'] = {PIP: PIP_SHA}
        with zipfile.ZipFile(build / 'downloads' / Path(PIP).name) as package:
            for member in package.namelist():
                if not member.endswith('/') and port_notices.NOTICE.match(Path(member).name):
                    sections.append(f'--- {member} ---\n' + package.read(member).decode())
    elif name == 'linux-python3-markupsafe':
        info['sources'] = {rebuild.URL: rebuild.SHA256}
        sections.append(port_notices.read_text(build / 'markupsafe/LICENSE.txt'))
    elif name == 'linux-python3-wheels':
        for path in sorted((build / 'root/wheels').rglob('*')):
            if path.is_file() and port_notices.NOTICE.match(path.name):
                sections.append(
                    f'--- {path.relative_to(build / "root")} ---\n' + port_notices.read_text(path)
                )
    if not sections:
        raise ValueError('no upstream notices for ' + name)
    # Debian notices often point to common-licenses, which the target lacks.
    refs = set(re.findall(r'/usr/share/common-licenses/([A-Za-z0-9.+-]+)', '\n'.join(sections)))
    for ref in sorted({token.rstrip('.') for token in refs}):
        path = Path('/usr/share/common-licenses') / ref
        if path.is_file():
            sections.append(f'--- {ref} ---\n' + port_notices.read_text(path))
    return '\n\n'.join(sections)
