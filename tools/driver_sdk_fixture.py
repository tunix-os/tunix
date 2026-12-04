"""Install the development package and sign a native external driver inside KVM."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

from root_image import create


def run(root, vm, package):
    if not (root / 'ports-root/usr/bin/gcc').is_file():
        raise ValueError('DRIVER_TEST_ROOT must contain a populated demo toolchain')
    with tempfile.TemporaryDirectory(prefix='driver-sdk-', dir=vm) as temp:
        image = Path(temp) / 'root.img'
        create(image, root / 'userspace', 'busybox', packages=root / 'ports-root',
               login='autologin', fixture_files=[(package, 'tmp/driver-dev.tpkg'),
               (Path('tests/driver-sdk/native-build'), 'usr/bin/native-build')])
        subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root',
                        '--shell', '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke',
                        '--memory-mib', '8192', '--native-product', 'driver-sdk',
                        '--root-source', image, '--executables', vm / 'userspace',
                        '--disk', vm / 'images/tunix.img', '--output', vm / 'results'], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('root', 'vm', 'package'):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    run(args.root, args.vm, args.package)
