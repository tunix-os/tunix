# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Install the development package and sign a native external driver inside KVM."""
import argparse
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile

from root_image import create
from tpkg_abi import RUNTIME_FILES


def run(root, vm, package, cpus):
    if not (root / 'ports-root/usr/bin/gcc').is_file():
        raise ValueError('DRIVER_TEST_ROOT must contain a populated demo toolchain')
    with tempfile.TemporaryDirectory(prefix='driver-sdk-', dir=vm) as temp:
        image = Path(temp) / 'root.img'
        # Use this VM's build-matched core and driver records. Only the
        # prebuilt ports (including native GCC) come from the demo tree.
        overlay = Path(temp) / 'ports'
        packages = root / 'ports-root'
        owners = json.loads((packages / '.tpkg-assembly.json').read_bytes())['owners']
        # Both the demo SDK and the VM core supply the native runtime. Drop
        # only the explicitly SDK-owned copies from a temporary overlay.
        # Package-owned collisions still go through the ordinary image checks.
        def omit_runtime(directory, _entries):
            if Path(directory) != packages / 'lib':
                return []
            return [name for name in RUNTIME_FILES
                    if owners.get('lib/' + name) == ['@sdk']]
        copy = os.link if packages.stat().st_dev == Path(temp).stat().st_dev else shutil.copy2
        shutil.copytree(packages, overlay, symlinks=True, copy_function=copy, ignore=omit_runtime)
        if owners.get('lib/libc.so.1') == ['@sdk']:
            shutil.copyfile(vm / 'userspace/libc.so.1', overlay / 'lib/libc.so.1')
            (overlay / 'lib/libc.so.1').chmod(0o755)
        # Native GCC can come from an older demo. Drivers link static PIE,
        # so selecting just the VM's shared libc leaves them using the demo's
        # headers and archive. Keep the test SDK separate from package-owned
        # files, which can be hard links to the developer's existing tree.
        sdk = vm / 'sdk/sysroot/usr'
        target = overlay / 'usr/libexec/driver-test'
        shutil.copytree(sdk / 'include', target / 'include')
        shutil.copytree(sdk / 'lib', target / 'lib', ignore=shutil.ignore_patterns('*.so'))
        create(image, vm / 'userspace', 'busybox', packages=overlay,
               login='autologin', fixture_files=[(package, 'tmp/driver-dev.tpkg'),
               (Path('tests/driver-sdk/pitched-display.cpp'), 'tmp/pitched-display.cpp'),
               (Path('tests/driver-sdk/linear-render.cpp'), 'tmp/linear-render.cpp'),
               (Path('tests/display_portability_test.cpp'), 'tmp/display-client.cpp'),
               (Path('userspace/libc/display_selection.hpp'), 'tmp/display_selection.hpp'),
               (Path('userspace/programs/desktop/native_topology.h'), 'tmp/native_topology.h'),
               (Path('tests/driver-sdk/native-build'), 'usr/bin/native-build')])
        subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root',
                        '--shell', '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke',
                        '--memory-mib', '8192', '--build-cpus', str(cpus),
                        '--native-product', 'driver-sdk',
                        '--root-source', image, '--executables', vm / 'userspace',
                        '--disk', vm / 'images/tunix.img', '--output', vm / 'results'], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('root', 'vm', 'package'):
        parser.add_argument(arg, type=Path)
    parser.add_argument('--cpus', type=int, default=2)
    args = parser.parse_args()
    run(args.root, args.vm, args.package, args.cpus)
