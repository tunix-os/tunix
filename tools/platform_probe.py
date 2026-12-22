#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run the desktop application workload on disposable, topology-matched KVM guests."""
import argparse
import json
import os
import re
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

import root_image
from qemu_platform import GUEST_MEMORY_MIB


def build_probes(cc, work, *, linux=False):
    program = work / 'platform-probe'
    plugin = work / 'platform-draw.so'
    common = [*cc, '-O2', '-Wall', '-Wextra', '-Werror']
    subprocess.run([*common, '-fPIC', '-shared', '-Wl,-soname,platform-draw.so',
                    'tests/platform/module.c', '-o', plugin], check=True)
    subprocess.run([*common, '-pthread', '-fPIC', '-pie', 'tests/platform/app.c',
                    *(['-ldl'] if linux else []), '-o', program], check=True)
    return [(program, 'usr/bin/platform-probe'), (plugin, 'usr/lib/platform-draw.so')]


def commands(args):
    # Rotate the first mode to avoid always charging a cold launch to direct IPC.
    modes = ['linux'] if args.linux else ['direct', 'mediated']
    for trial in range(args.trials):
        for mode in modes:
            yield (f'/usr/bin/platform-probe {args.workers} {mode} || '
                   f"{{ echo 'platform failure {mode} trial={trial}'; exit 1; }}\n")
        modes.reverse()
    yield "echo 'platform benchmark passed'\n"


def tunix(args, work):
    vm = args.build_dir / 'ports-vm'
    fixtures = build_probes([args.build_dir / 'sdk/bin/x86_64-unknown-tunix-cc'], work)
    fixtures.append((args.build_dir / 'sdk/sysroot/lib/libc.so.1', 'lib/libc.so.1'))
    script = work / 'platform-bench'
    script.write_text('#!/bin/sh\nset -eu\n' + ''.join(commands(args)))
    boot = vm / 'images' / ('tunix-uefi.img' if args.uefi else 'tunix.img')
    root = work / 'disk.img'
    root_image.create(root, vm / 'userspace', 'busybox', login='autologin', size_mb=512,
                      fixture_files=[*fixtures, (script, 'usr/bin/platform-bench', 0o755)])
    subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                    '--shell-kind', 'busybox', '--one-disk', '--sdk-benchmark',
                    '--native-product', 'platform', '--root-source', root,
                    '--memory-mib', str(args.memory_mib), '--executables', vm / 'userspace',
                    '--vcpu-pins', args.vcpu_pins, '--helper-cpus', args.helper_cpus,
                    '--vendor', args.vendor, '--disk', boot, '--output', args.output,
                    *(['--uefi'] if args.uefi else [])], check=True)
    stem = 'uefi' if args.uefi else 'bios'
    return (args.output / f'{stem}-{args.vendor}-root-shell-one-disk.platform.txt').read_text()


def linux(args, work):
    """Only inspect host-built Linux binaries. Never run a Tunix target on the host."""
    from interactive_fixture import configure_topology
    from qemu_affinity import (Qmp, cpu_list, host_topology, pin_helpers, pin_vcpus,
                               validate_pins, verify_affinity)
    from qemu_platform import native_wait_args, native_wait_profile
    from smoke import LOCAL_QEMU
    from storage_linux import initramfs

    pins, helpers = cpu_list(args.vcpu_pins), cpu_list(args.helper_cpus)
    validate_pins(pins, helpers, host_topology())
    sdk = json.loads((args.build_dir / 'sdk/sdk.json').read_text())
    flags = [f for f in sdk['flags'] if f.startswith(('-m', '-flto', '-fcf-protection='))]
    files = build_probes(['cc', *flags, '-Wl,-z,shstk'], work, linux=True)
    # This is a scratch initramfs, with no host mounts. Include only the
    # loader and the dependencies of our two known Linux test binaries.
    libraries = set()
    for program, _ in files:
        lines = subprocess.check_output(['ldd', program], text=True)
        if 'not found' in lines:
            raise RuntimeError(lines)
        for path in re.findall(r'(?:^|\s)(/[^ ]+)\s+\(0x', lines, re.M):
            libraries.add(Path(path))
    files.extend((lib, str(lib)[1:]) for lib in sorted(libraries))
    script = ('ip link set lo up\necho "platform linux ready"\nsleep 2\n'
              + ''.join(commands(args)) + 'sleep 2\npoweroff -f\n')
    archive = initramfs(work, args.kernel, script, files=files, drivers=('8250',))
    serial = args.output / 'linux.serial'
    serial.unlink(missing_ok=True)
    # Use a short socket name even under a deeply nested checkout.
    qmp = work / 'qmp'
    cmd = ['taskset', '-c', args.helper_cpus, str(LOCAL_QEMU),
           '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
           *native_wait_args('host,migratable=off', native_wait_profile()),
           '-smp', str(len(pins)), '-m', str(args.memory_mib) + 'M',
           '-display', 'none', '-nic', 'none', '-monitor', 'none',
           '-device', ('amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'
                       if args.vendor == 'amd' else 'intel-iommu,id=vi,intremap=on'),
           '-serial', f'file:{serial}', '-kernel', str(args.kernel.resolve()), '-initrd', str(archive),
           '-append', 'console=ttyS0 rdinit=/init', '-no-reboot', '-S',
           '-qmp', 'unix:qmp,server=on,wait=off']
    import qemu_backing
    configure_topology(cmd, pins)
    cmd = qemu_backing.command(cmd)
    (args.output / 'linux.command.json').write_text(json.dumps(cmd, indent=2))

    with (args.output / 'linux.stderr').open('w') as errors:
        process = subprocess.Popen(cmd, stderr=errors, cwd=work)
        monitor = None
        try:
            monitor = Qmp(qmp, process)
            placement = pin_vcpus(monitor, process, pins, helpers)
            monitor.command('cont')
            for marker in ('platform linux ready', 'platform benchmark passed'):
                deadline = time.monotonic() + max(60, 10 * args.trials)
                while True:
                    text = serial.read_text(errors='replace') if serial.exists() else ''
                    if 'platform failure' in text or 'Kernel panic' in text or process.poll() is not None:
                        raise RuntimeError(f'Linux guest failed, see {serial}')
                    if marker in text:
                        break
                    if time.monotonic() >= deadline:
                        raise RuntimeError(f'Linux missing {marker}, see {serial}')
                    time.sleep(.1)
                if marker.endswith('ready'):
                    placement['warmup_moves'] = pin_helpers(process, placement)
                    placement['warmup'] = verify_affinity(process, placement)
            placement['after'] = verify_affinity(process, placement)
            placement['host_memory'] = qemu_backing.snapshot(process)
            (args.output / 'linux.affinity.json').write_text(json.dumps(placement, indent=2))
            if process.wait(timeout=15):
                raise RuntimeError('Linux benchmark did not shut down cleanly')
        finally:
            if monitor:
                monitor.close()
            if process.poll() is None:
                process.kill()
                process.wait()
    return text


def summary(args, result):
    modes = ['linux'] if args.linux else ['direct', 'mediated']
    records = []
    running = None
    seen = set()
    for line in result.splitlines():
        if not line.startswith(('platform start ', 'platform rpc ', 'platform cpu ', 'platform usage ',
                                'platform profile ', 'platform verified ')):
            continue
        fields = line.split()
        record = dict(kind=fields[1])
        for field in fields[2:]:
            key, value = field.split('=', 1)
            record[key] = int(value) if value.isdecimal() else value
        if record['mode'] not in modes or record.get('workers', args.workers) != args.workers:
            raise RuntimeError(f'inconsistent benchmark row {line}')
        # Validate trial boundaries before grouping. A duplicate CPU line
        # must never compensate for a missing measurement on the next run.
        if record['kind'] == 'start' and running is None:
            running = record['mode']
            seen.clear()
        key = record['kind'], record.get('phase')
        if record['mode'] != running or key in seen:
            raise RuntimeError(f'out of sequence benchmark row {line}')
        seen.add(key)
        if record['kind'] == 'verified':
            running = None
        records.append(record)
    if running is not None:
        raise RuntimeError(f'incomplete {running} benchmark')
    report = {'workers': args.workers, 'trials': args.trials, 'memory_mib': args.memory_mib,
              'pins': args.vcpu_pins, 'helpers': args.helper_cpus, 'iommu': args.vendor,
              'kernel': str(args.kernel) if args.linux else 'tunix',
              'boot': 'direct' if args.linux else 'uefi' if args.uefi else 'bios',
              'records': records, 'medians': {}}
    for mode in modes:
        rows = [r for r in records if r['mode'] == mode]
        for kind in ['start', 'verified'] + ([] if args.linux else ['usage']):
            if sum(r['kind'] == kind for r in rows) != args.trials:
                raise RuntimeError(f'missing {mode} {kind} trial')
        metrics = {}
        for phase in ['ping', 'bulk', 'mixed']:
            group = [r for r in rows if r['kind'] == 'rpc' and r['phase'] == phase]
            cpu = [r for r in rows if r['kind'] == 'cpu' and r['phase'] == phase]
            if len(group) != args.trials or len(cpu) != args.trials:
                raise RuntimeError(f'missing {mode} {phase} samples')
            for row, times in zip(group, cpu):
                if (not times['client_ns'] or not times['worker_ns']
                        or not 0 < row['p50_ns'] <= row['p95_ns'] <= row['p99_ns'] <= row['max_ns']
                        or not row['wall_us'] or row['samples'] < args.workers
                        or row['samples'] % args.workers):
                    raise RuntimeError(f'invalid platform measurement {row}')
            metrics[phase] = {name: statistics.median(row[name] for row in group)
                              for name in ['wall_us', 'p50_ns', 'p95_ns', 'p99_ns', 'max_ns']}
            metrics[phase]['cpu_ns_per_rpc'] = round(statistics.median(
                (r['client_ns'] + r['worker_ns']) / trial['samples']
                for trial, r in zip(group, cpu)))
            print(mode, phase, metrics[phase])
        report['medians'][mode] = metrics
    (args.output / 'summary.json').write_text(json.dumps(report, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--trials', type=int, default=3)
    parser.add_argument('--memory-mib', type=int, default=GUEST_MEMORY_MIB)
    parser.add_argument('--vcpu-pins', default='1,2')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    parser.add_argument('--linux', action='store_true')
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--kernel', type=Path, default=Path('/boot/vmlinuz-' + os.uname().release))
    args = parser.parse_args()
    if args.linux and args.uefi:
        parser.error('reference uses direct Linux kernel boot')
    if args.trials < 1 or args.workers < 1:
        parser.error('need positive trial and worker counts')
    args.build_dir = args.build_dir.resolve()
    if not args.linux and args.kernel != Path('/boot/vmlinuz-' + os.uname().release):
        parser.error('--kernel requires --linux')
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    # An interrupted run may leave useful serial diagnostics, but a saved
    # summary must always refer to the new, fully verified measurements.
    (args.output / 'summary.json').unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='platform-', dir=args.build_dir) as tmp:
        result = (linux if args.linux else tunix)(args, Path(tmp))
    summary(args, result)


if __name__ == '__main__':
    main()
