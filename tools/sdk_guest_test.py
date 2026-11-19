#!/usr/bin/env python3
"""Run staged SDK applications in a disposable Tunix ext2 root, never on Linux."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import shutil
import tempfile
import root_image
from toolchain_guest_config import default_jobs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--build-jobs', type=int, choices=range(2, 33), default=max(2, default_jobs()))
    parser.add_argument('--dg-work', type=Path)
    parser.add_argument('--perl-source', type=Path, help='pinned Perl release for a native build')
    parser.add_argument('--cmake-source', type=Path, nargs='?', const=Path('.'), help='pinned CMake source for its native rebuild')
    parser.add_argument('--libtool-source', type=Path, help='pinned Libtool release for a native build')
    parser.add_argument('--toolchain-root', type=Path)
    parser.add_argument('--maintainer-tools', action='store_true')
    parser.add_argument('--compiler-install', action='store_true')
    parser.add_argument('--toolchain-probes', type=Path)
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--pressure', action='store_true')
    parser.add_argument('--coreutils', action='store_true')
    parser.add_argument('--utilities', action='store_true')
    parser.add_argument('--utilities-benchmark', action='store_true')
    parser.add_argument('--pipe-benchmark', action='store_true')
    parser.add_argument('--jobserver-make', type=Path, help='Tunix GNU Make binary for recursive FIFO testing')
    parser.add_argument('--bash-tools', action='store_true')
    parser.add_argument('--terminal-tools', action='store_true')
    parser.add_argument('--htop', action='store_true')
    parser.add_argument('--wave7-tools', action='store_true')
    parser.add_argument('--storage-tools', action='store_true')
    parser.add_argument('--tpkg-tools', action='store_true')
    parser.add_argument('--transport', choices=('ahci', 'nvme'), default='ahci')
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    parser.add_argument('--vim', action='store_true')
    parser.add_argument('--https-tools', action='store_true')
    parser.add_argument('--https-internet', action='store_true')
    parser.add_argument('--https-benchmark', action='store_true')
    parser.add_argument('--https-cpu-pm', action='store_true')
    parser.add_argument('--vcpu-pins', default='1,2')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    args = parser.parse_args()
    build = args.build_dir.resolve()
    if sum((args.pressure, args.coreutils, args.utilities, args.utilities_benchmark, args.bash_tools, args.terminal_tools, args.vim, args.https_tools, args.wave7_tools, args.htop, args.storage_tools, args.tpkg_tools)) > 1:
        parser.error('select one guest fixture')
    if (args.pipe_benchmark or args.jobserver_make) and not args.bash_tools:
        parser.error('pipe and jobserver fixtures require --bash-tools')
    fixtures = [('tests/bash-port.sh', 'tmp/bash-port.sh')] if args.bash_tools else []
    if args.htop:
        probe = build / 'htop-test'
        subprocess.run([build / 'sdk/bin/x86_64-unknown-tunix-cc', '-Wall', '-Wextra', '-Werror',
                        'tests/ports/htop/interactive.c', '-o', probe], check=True)
        fixtures.append((probe, 'usr/bin/htop-test'))
    if args.toolchain_probes:
        fixtures += [(args.toolchain_probes / name, 'usr/bin/' + name) for name in ('gnu-ed', 'sdk-ed')]
        fixtures.append(('tests/toolchain/compare-ed.sh', 'usr/bin/compare-ed'))
        fixtures += [(args.toolchain_probes / ('gnu-' + kind), 'usr/bin/gnu-' + kind)
                     for kind in ('dynamic', 'static', 'hosted', 'protector')]
        fixtures += [(args.toolchain_probes / name, 'usr/lib/' + name) for name in
                     ('libgcc_s.so.1', 'libstdc++.so.6', 'libm.so.1', 'libgnu-probe.so')]
    if args.compiler_install:
        if not args.toolchain_root:
            parser.error('compiler installation requires a signed repository overlay')
        fixtures.append(('tests/toolchain/install-compiler.sh', 'usr/bin/install-compiler'))
    if args.maintainer_tools and (not args.toolchain_root or args.perl_source):
        parser.error('maintainer tools require a maintainer root')
    if sum(x is not None for x in (args.perl_source, args.libtool_source, args.cmake_source)) > 1:
        parser.error('select one native product')
    native_product = 'perl' if args.perl_source else 'libtool' if args.libtool_source else 'cmake' if args.cmake_source else None
    if args.cmake_source:
        fixtures.append(("tests/toolchain/cmake-process.cmake", "usr/share/cmake-process-test.cmake"))
    if native_product:
        import hashlib
        release = args.perl_source or args.libtool_source or args.cmake_source
        port = Path('ports') / native_product
        checksum = json.loads((port / 'package.json').read_text())['source']['sha256']
        if args.cmake_source == Path('.'):
            from port_sources import fetch_file
            release = build / 'distfiles' / (checksum + '.tar')
            source = json.loads((port / 'package.json').read_text())['source']
            fetch_file(source['url'], release, checksum)
        with release.open('rb') as stream:
            if not args.toolchain_root or checksum != hashlib.file_digest(stream, 'sha256').hexdigest():
                parser.error('native build requires a compiler root and the pinned release')
        # A private host distfile cache can use 0600. Install its verified
        # public release for the guest's unprivileged build account.
        fixtures.append((release, 'usr/share/toolchain-' + native_product + '.tar.xz', 0o644))
        patches = port / 'patches'
        fixtures.append((patches / 'series', 'usr/share/toolchain-' + native_product + '-series'))
        for delta in (patches / 'series').read_text().splitlines():
            fixtures.append((patches / delta, 'usr/share/' + delta))
    if args.dg_work:
        fixtures += [(entry, 'usr/share/dg-' + entry.name) for entry in args.dg_work.glob('fixture-*')]
        fixtures += [(args.dg_work / 'dg-program', 'usr/bin/dg-program'),
                     (args.dg_work / 'input', 'usr/share/dg-input')]
        fixtures += [(args.dg_work / name, 'usr/lib/' + name) for name in
                     ('libgcc_s.so.1', 'libstdc++.so.6', 'libm.so.1')]
    if args.toolchain_root or args.dg_work:
        runner = args.build_dir.resolve() / 'tests/toolchain-build-user'
        runner.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([args.build_dir.resolve() / 'sdk/bin/x86_64-unknown-tunix-gcc', '-O2',
                        'tests/toolchain/build-user.c', '-o', runner], check=True)
        script = Path('tests/toolchain/native-build.sh')
        if args.dg_work:
            script = args.dg_work / 'command'
        elif native_product:
            script = Path('tests/toolchain') / ('native-' + native_product + '.sh')
        elif args.maintainer_tools:
            script = Path('tests/toolchain/native-autotools.sh')
        fixtures += [(runner, 'usr/bin/native-build'), (script, 'usr/share/native-build.sh')]
    if args.jobserver_make:
        fixtures += [(args.jobserver_make, 'tmp/gnu-make'), ('tests/fifo-jobserver.mk', 'tmp/jobserver.mk')]
    if args.coreutils:
        recipe = json.loads(Path('ports/coreutils/package.json').read_text())
        expected = {entry['to'] for entry in recipe['install_files']
                    if entry['to'].startswith('usr/bin/')}
        installed = {str(path.relative_to(build / 'ports-root'))
                     for path in (build / 'ports-root/usr/bin').iterdir()
                     if path.name != 'coreutils-smoke'}
        if not expected <= installed:
            raise RuntimeError('coreutils test payload differs from the reviewed command profile')
    vm = build / 'ports-vm'
    subprocess.run(['make', 'disk', 'disk-uefi', 'root-programs', 'check-gpr', 'BUILD_DIR=' + str(vm),
                    'ROOT_DISK=1', 'ROOT_TRANSPORT=' + args.transport, 'ROOT_BOOT_TEST=1', 'BUSYBOX=1', 'BASH=0',
                    'SELF_TESTS=0', 'SCHED_DEBUG=0'], check=True, close_fds=False)
    if args.toolchain_probes or args.toolchain_root or args.dg_work:
        if not args.toolchain_root or not (args.toolchain_root / 'lib/libc.so.1').is_file():
            fixtures.append((build / 'sdk/sysroot/lib/libc.so.1', 'lib/libc.so.1'))
    root = vm / 'sdk-root.img'
    if args.https_tools:
        import https_fixture
        with https_fixture.server(benchmark=args.https_benchmark, output=vm / 'https-linux.json',
                                  pins=args.vcpu_pins, helpers=args.helper_cpus) as (port, cert, http_port):
            with tempfile.TemporaryDirectory(prefix='https-root-', dir=build) as work:
                overlay = Path(work) / 'packages'
                shutil.copytree(build / 'ports-root', overlay, symlinks=True)
                (overlay / 'etc/ssl/test-peer.pem').write_bytes(cert.read_bytes())
                root_image.create(root, vm / 'userspace', 'busybox', replace=True, login='autologin',
                                  packages=overlay, network='user', size_mb=512)
                subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root',
                    '--shell', '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke',
                    '--https-tools', '--https-port', str(port), '--https-http-port', str(http_port), '--nic', '--root-source', str(root),
                    '--vcpu-pins', args.vcpu_pins, '--helper-cpus', args.helper_cpus,
                    *(['--https-benchmark'] if args.https_benchmark else []),
                    *(['--https-internet'] if args.https_internet else []),
                    *(['--https-cpu-pm'] if args.https_cpu_pm else []),
                    '--executables', str(vm / 'userspace'), '--disk',
                    str(vm / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img')),
                    '--output', str(vm / ('https-benchmark-results' if args.https_benchmark else
                                         'https-uefi-results' if args.uefi else 'https-results')),
                    *(['--uefi'] if args.uefi else [])], check=True)
        return
    if args.tpkg_tools:
        import tpkg_fixture
        with tempfile.TemporaryDirectory(prefix='tpkg-root-', dir=build) as work:
            work = Path(work)
            overlay = work / 'packages'
            shutil.copytree(build / 'ports-root', overlay, symlinks=True)
            tpkg_fixture.prepare(work, overlay)
            with tpkg_fixture.repository_server(work, overlay):
                seed = work / 'registration.json'
                root_image.create(root, vm / 'userspace', 'busybox', replace=True, login='autologin',
                                  packages=overlay, network='user', size_mb=512, package_seed=seed)
                shutil.copyfile(seed, overlay / 'usr/share/tpkg-test/registration.json')
                root_image.create(root, vm / 'userspace', 'busybox', replace=True, login='autologin',
                                  packages=overlay, network='user', size_mb=512)
                subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                                '--shell-kind', 'busybox', '--one-disk', '--nic', '--tpkg-tools',
                                '--transport', args.transport, '--vendor', args.vendor,
                                '--root-source', str(root), '--executables', str(vm / 'userspace'),
                                '--disk', str(vm / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img')),
                                '--output', str(vm / ('tpkg-uefi-results' if args.uefi else 'tpkg-results')),
                                *(['--uefi'] if args.uefi else [])], check=True)
        return
    elif args.utilities:
        import userland_fixture
        with tempfile.TemporaryDirectory(prefix='wave3-root-', dir=build) as work:
            overlay = Path(work) / 'packages'
            shutil.copytree(build / 'ports-root', overlay, symlinks=True)
            userland_fixture.prepare(overlay / 'usr/share/wave3-tests')
            root_image.create(root, vm / 'userspace', 'busybox', replace=True, login='autologin',
                              packages=overlay, size_mb=512)
    else:
        root_image.create(root, vm / 'userspace', 'busybox', replace=True, login='autologin',
                          packages=args.toolchain_root or (None if args.toolchain_probes or args.dg_work else build / 'ports-root'),
                          fixture_files=fixtures,
                          size_mb=12288 if args.cmake_source else 3072 if native_product else 1024 if args.toolchain_root else 512 if args.terminal_tools or args.vim else 256)
    subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                    '--shell-kind', 'busybox', *([] if args.storage_tools else ['--one-disk']),
                    '--transport', args.transport, '--vendor', args.vendor, '--sdk-smoke', '--root-source', str(root),
                    '--executables', str(vm / 'userspace'), '--disk',
                    str(vm / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img')),
                    '--output', str(vm / ('sdk-uefi-results' if args.uefi else 'sdk-results')),
                    *(['--uefi'] if args.uefi else []),
                    *(['--sdk-pressure', '--memory-mib', '256'] if args.pressure else []),
                    *(['--coreutils'] if args.coreutils else []),
                    *(['--dg-run', '--native-build'] if args.dg_work else []),
                    *(['--native-product', native_product] if native_product else []),
                    *(['--maintainer-tools'] if args.maintainer_tools else []),
                    *(['--compiler-install'] if args.compiler_install else []),
                    *(['--native-build', '--build-cpus', str(args.build_jobs), '--memory-mib',
                       str(max(2048, (768 if args.cmake_source else 256) * args.build_jobs))] if args.toolchain_root else []),
                    *(['--toolchain-probes'] if args.toolchain_probes else []),
                    *(['--utilities'] if args.utilities else []),
                    *(['--bash-tools'] if args.bash_tools else []),
                    *(['--pipe-benchmark', '--vcpu-pins', args.vcpu_pins, '--helper-cpus', args.helper_cpus] if args.pipe_benchmark else []),
                    *(['--terminal-tools'] if args.terminal_tools else []),
                    *(['--htop', '--vcpu-pins', args.vcpu_pins, '--helper-cpus', args.helper_cpus] if args.htop else []),
                    *(['--wave7-tools'] if args.wave7_tools else []),
                    *(['--storage-tools'] if args.storage_tools else []),
                    *(['--vim'] if args.vim else []),
                    *(['--utilities-benchmark', '--vcpu-pins', args.vcpu_pins,
                       '--helper-cpus', args.helper_cpus] if args.utilities_benchmark else [])], check=True)


if __name__ == '__main__':
    main()
