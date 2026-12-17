"""Check the actual staged Qt payload, including runtime-loaded plugins."""
import argparse
import os
from pathlib import Path
import subprocess


def readelf(path, *options):
    return subprocess.check_output(['readelf', '--wide', *options, str(path)], text=True,
                                   env=dict(os.environ, LC_ALL='C'))


def check_image(path):
    report = readelf(path, '--program-headers', '--dynamic', '--notes')
    for marker in ('SHSTK', 'GNU_RELRO', 'GNU_STACK', '(HASH)', 'BIND_NOW'):
        if marker not in report:
            raise SystemExit(f'{path} lacks {marker}')
    for line in report.splitlines():
        if any(tag in line for tag in ('TEXTREL', '(RUNPATH)', '(RPATH)')):
            raise SystemExit(f'{path} has unsupported dynamic entry {line.strip()}')
        fields = line.split()
        if fields and fields[0] in ('LOAD', 'GNU_STACK'):
            flags = ''.join(fields[6:-1])
            if 'E' in flags and (fields[0] == 'GNU_STACK' or 'W' in flags):
                raise SystemExit(f'{path} has unsafe segment {line.strip()}')


def check_imports(path, required):
    # The guest can pass functional tests even when Qt has silently switched
    # to its generic Unix fallback. Verify the native paths survived linking.
    report = readelf(path, '--dyn-syms')
    imports = {row[7] for row in map(str.split, report.splitlines())
               if len(row) >= 8 and row[6] == 'UND'}
    missing = set(required) - imports
    if missing:
        raise SystemExit(f'{path} lacks native imports {sorted(missing)}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='staged ports-root')
    parser.add_argument('fixture', choices=('qt6', 'quickshell'))
    args = parser.parse_args()
    usr = args.root / 'usr'
    programs = (['quickshell'] if args.fixture == 'quickshell'
                else ['qt-core', 'qt-gui', 'qt-javascript', 'qt-quick'])
    images = {usr / 'bin' / name for name in programs}
    images.add(usr / 'plugins/platforms/libqwayland.so')
    if args.fixture == 'quickshell':
        images.add(usr / 'qml/Tunix/System/libTunixSystem.so')
    for pattern in ('lib/libQt6*.so.*', 'plugins/**/*.so', 'qml/**/*.so'):
        images.update(path for path in usr.glob(pattern) if not path.is_symlink())
    for path in sorted(images):
        check_image(path)
    check_imports(usr / 'lib/libQt6Core.so.6',
                  ['pthread_create', 'tunix_wait32', 'tunix_wake32', 'epoll_wait'])
    check_imports(usr / 'lib/libQt6Network.so.6',
                  ['tunix_network_management', 'connect', 'getaddrinfo'])
    check_imports(usr / 'lib/libQt6Qml.so.6',
                  ['tunix_jit_available', 'tunix_jit_allocate', 'tunix_jit_publish'])
    print(f'PASS: {len(images)} Qt ELF images and native thread, network and JIT imports')


if __name__ == '__main__':
    main()
