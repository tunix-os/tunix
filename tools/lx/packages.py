#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Assemble opt-in Linux runtime packages without exporting any native SONAME."""

import argparse
import json
from pathlib import Path
import shutil
import sys
import tempfile

# Local packaging tools are imported from the checkout.
# ruff: noqa: E402
TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import ports
import port_notices
import tpkg
import tpkg_image
from notices import notices
from runtime import PREFIX, PYTHON, image_record, install, publish, verify

VERSIONS = {
    'linux-run': '1',
    'linux-runtime': '2.43+lx1',
    'linux-utils': '1',
    'linux-desktop': '1',
    'linux-python3': '3.13',
    'linux-python3-pip': '25.1.1',
    'linux-python3-markupsafe': '3.0.4',
    'linux-python3-wheels': '1',
}


def owner(guest, runtime):
    if runtime['images'].get(guest, {}).get('desktop') or guest.startswith(
        ('/usr/share/fonts/', '/etc/fonts/', '/usr/share/X11/', '/usr/share/icons/')
    ):
        return 'linux-desktop'
    if guest.startswith('/wheels/'):
        return 'linux-python3-wheels'
    if guest.startswith('/usr/lib/python3/dist-packages/markupsafe/'):
        return 'linux-python3-markupsafe'
    if guest.startswith(('/usr/share/python-wheels/', '/usr/lib/python3/dist-packages/pip.')):
        return 'linux-python3-pip'
    if guest.startswith('/usr/lib/' + PYTHON + '/') or guest == '/usr/bin/' + PYTHON:
        return 'linux-python3'
    if guest.startswith(('/usr/bin/', '/bin/')):
        return 'linux-utils'
    return 'linux-runtime'


def package(build, output, runtime, name, dependencies, target, evidence):
    with tempfile.TemporaryDirectory(dir=output) as temp:
        root = Path(temp) / 'payload'
        root.mkdir()
        record = tpkg_image.system_manifest(name, VERSIONS[name], target, dependencies)
        if name == 'linux-run':
            install(root, 'usr/bin/linux-run', build.parent / 'userspace/linux-run.elf', True)
            install(root, 'usr/share/man/man1/linux-run.1', build.parent / 'userspace/linux-run.1')
            notice = port_notices.project(name)
        else:
            images = {
                path: entry
                for path, entry in runtime['images'].items()
                if owner(path, runtime) == name
            }
            abi = dict(version=1, architecture='x86_64', images={})
            record['linux_abi'] = abi
            if name == 'linux-python3-wheels':
                abi['qualification'] = runtime['qualification']
                if evidence:
                    abi['evidence'] = evidence
            notice = notices(build, name, images, abi)
            base = root / PREFIX
            # Packages share only directories. Supplying per-package manifests
            # makes removal and replacement atomic with the matching images.
            catalog = []
            for path in sorted((build / 'root').rglob('*')):
                relative = path.relative_to(build / 'root')
                guest = '/' + str(relative)
                destination = base / relative
                if not path.is_symlink() and path.is_dir():
                    if name == 'linux-runtime' and not any(path.iterdir()):
                        destination.mkdir(parents=True, exist_ok=True)
                    continue
                if owner(guest, runtime) != name or guest.startswith('/etc/linux-run.d/'):
                    continue
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, destination, follow_symlinks=False)
                if path.is_symlink():
                    continue
                image = images.get(guest)
                destination.chmod(0o755 if image and image['kind'] != 'dso' else 0o644)
                if not image:
                    continue
                if tpkg.file_hash(destination) != image['sha256']:
                    raise ValueError('image changed during packaging: ' + guest)
                role = {'exec': 'program', 'interp': 'interpreter', 'dso': 'library'}[image['kind']]
                if image['shstk'] != 'declared':
                    if name != 'linux-python3-wheels' or role != 'library':
                        raise ValueError('undeclared Linux image: ' + guest)
                    role = 'candidate'
                abi['images'][str(PREFIX / relative)] = image_record(image, role)
                if image['kind'] != 'interp':
                    catalog.append(f"{image['kind']} {guest}\n")
            if len(images) != len(abi['images']):
                raise ValueError('incomplete Linux package ' + name)
            if catalog:
                directory = base / 'etc/linux-run.d'
                directory.mkdir(exist_ok=True, parents=True)
                manifest = directory / (name + '.list')
                manifest.write_text(
                    ''.join(sorted(catalog, key=lambda line: line.split(' ', 1)[1]))
                )
                manifest.chmod(0o644)
        port_notices.install(root, name, notice)
        for path in root.rglob('*'):
            if not path.is_symlink() and path.is_dir():
                path.chmod(0o755)
        record['files'] = ports.inventory(root)
        archive = output / (name + '-' + VERSIONS[name] + '.tpkg')
        tpkg.pack(archive, record, root)
        tpkg.unpack(archive, Path(temp), lambda m: m == record, ports.inventory)
        return record, archive


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument(
        '--evidence', type=Path, help='attach the reviewed pair of VM results to candidate metadata'
    )
    args = parser.parse_args()
    build = args.build.resolve()
    runtime = verify(build / 'root')
    evidence = None
    if args.evidence:
        from qualification import review

        evidence = review(build, args.evidence)
    target = json.loads(tpkg_image.TARGET.read_bytes())
    records = {}
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        output = Path(tmp) / 'packages'
        output.mkdir()
        for name in VERSIONS:
            if name == 'linux-desktop' and '/usr/bin/lx-window' not in runtime['images']:
                continue
            if name == 'linux-python3-wheels' and not runtime.get('qualification'):
                continue
            deps = []
            if name == 'linux-runtime':
                deps.append('linux-run=1')
            elif name == 'linux-python3-wheels':
                # The approval covers every cataloged DSO, even optional
                # dlopen providers with no DT_NEEDED edge from the wheels.
                # Preserve the tested set on partial installs and removals.
                program = runtime['qualification']['program']
                providers = {
                    owner(path, runtime)
                    for path, image in runtime['images'].items()
                    if image['kind'] != 'exec' or path == program
                }
                deps = [f'{p}={VERSIONS[p]}' for p in sorted(providers - {name})]
            elif name.startswith('linux-python3-'):
                deps.append('linux-python3=' + VERSIONS['linux-python3'])
            elif name != 'linux-run':
                deps.append('linux-runtime=' + VERSIONS['linux-runtime'])
            records[name], path = package(build, output, runtime, name, deps, target, evidence)
            print('Verified', path.name)
        tpkg.check_versions(records)
        # Replace only this tool's own product directory, after a complete
        # unpack and inventory check of every output. Never alter the demo.
        live = build / 'packages'
        if verify(build / 'root') != runtime:
            raise ValueError('staged runtime changed during packaging')
        publish(output, live)
    print('Linux runtime packages:', live)


if __name__ == '__main__':
    main()
