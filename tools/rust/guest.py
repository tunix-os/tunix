#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise native compiler binaries as an ordinary user on a disposable Tunix disk."""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import root_image  # noqa: E402
from qemu_affinity import cpu_list  # noqa: E402
from toolchain_guest_config import bootstrap_memory_mib, default_jobs  # noqa: E402


def run():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--product', choices=['llvm', 'rust'], default='rust')
    parser.add_argument('work', type=Path)
    parser.add_argument('overlay', type=Path)
    parser.add_argument('script', type=Path)
    parser.add_argument('--sdk', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=default_jobs())
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--workload-mib', type=int, default=16)
    parser.add_argument('--benchmark', action='store_true')
    parser.add_argument('--install', action='store_true')
    parser.add_argument('--install-lock', type=Path, help='install just the requested ports')
    parser.add_argument('--vcpu-pins', type=cpu_list)
    parser.add_argument('--helper-cpus', type=cpu_list)
    args = parser.parse_args()
    work = args.work.resolve()
    vm = work / ('vm-perf' if args.benchmark or args.install or args.install_lock else 'vm')
    out = vm / args.script.stem
    extra = ['--sdk-smoke']
    if args.benchmark:
        from benchmark import compare, measure_host, pinning

        pins, helpers = pinning(args.vcpu_pins, args.helper_cpus)
        args.jobs = len(cpu_list(pins))
        args.workload_mib = 128
        out = out / args.vendor / ('cpus-' + pins)
        out.mkdir(parents=True, exist_ok=True)
        extra = ['--sdk-benchmark', '--vcpu-pins', pins, '--helper-cpus', helpers]
        measure_host(work, out, pins, args.jobs)
    runner = work / 'native-build'
    subprocess.run(
        [
            args.sdk / 'bin/x86_64-unknown-tunix-cc',
            '-O2',
            'tests/toolchain/build-user.c',
            '-o',
            runner,
        ],
        check=True,
    )
    files = [(args.script, 'usr/share/native-build.sh', 0o644)]
    if args.install or args.install_lock:
        files.append((args.script.with_name('install.sh'), 'usr/bin/native-build', 0o755))
        files.append((runner, 'usr/bin/rust-user-test', 0o755))
        if args.install_lock:
            import tpkg
            from tpkg_workflow import DEFAULT_CACHE, read_lock, verify_archive

            record, entries = read_lock(args.install_lock)
            cache = tpkg.Cache(DEFAULT_CACHE)
            for name in record['requested']:
                path = cache.blob(entries[name]['sha256'])
                verify_archive(path, entries[name])
                files.append((path, f'usr/share/{name}.tpkg', 0o644))
        else:
            out = vm / 'install'
            files.extend(
                (p, 'usr/share/' + p.name, 0o644) for p in (work / 'packages').glob('*.tpkg')
            )
    else:
        files.append((runner, 'usr/bin/native-build'))
    if not (args.overlay / 'lib/libc.so.1').exists():
        files.append((vm / 'userspace/libc.so.1', 'lib/libc.so.1'))
    with tempfile.TemporaryDirectory(dir=vm) as tmp:
        disk = Path(tmp) / 'root.img'
        root_image.create(
            disk,
            vm / 'userspace',
            'busybox',
            login='autologin',
            packages=args.overlay,
            fixture_files=files,
            workload_mb=args.workload_mib,
        )
        subprocess.run(
            [
                sys.executable,
                'tools/ahci_test.py',
                '--profile',
                'root',
                '--shell',
                '--shell-kind',
                'busybox',
                '--one-disk',
                *extra,
                '--native-product',
                args.product,
                '--build-cpus',
                str(args.jobs),
                '--memory-mib',
                str(bootstrap_memory_mib(args.jobs)),
                '--vendor',
                args.vendor,
                '--root-source',
                disk,
                '--executables',
                vm / 'userspace',
                '--disk',
                vm / 'images' / ('tunix-uefi.img' if args.uefi else 'tunix.img'),
                '--output',
                out,
                *(['--uefi'] if args.uefi else []),
            ],
            check=True,
        )
    if args.benchmark:
        compare(out)


if __name__ == '__main__':
    run()
