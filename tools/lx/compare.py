#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Compare a native control and the same Linux ELF on Tunix and Linux."""

import argparse
from contextlib import closing
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time

from archives import digest
from linux_guest import library_files  # also imports the common tools directory
from qemu_affinity import Qmp, host_topology, pin_helpers, pin_vcpus, validate_pins, verify_affinity
from storage_linux import initramfs


def sample(log, role):
    lines = re.findall(rf"^LX compare {role}: ([\w= ]+) ps\r?$", log, re.M)
    if len(lines) != 1:
        raise RuntimeError(f"missing or duplicate {role} sample")
    pairs = [field.split('=') for field in lines[0].split()]
    times = {op: int(ps) / 1000 for op, ps in pairs}
    if len(times) != len(pairs) or not times or min(times.values()) <= 0:
        raise RuntimeError(f"invalid {role} timings")
    return times


def linux(args, work, log, workload):
    # Reuse the exact KVM CPU, memory and topology of the just-finished
    # Tunix measurement. Keep the reference free of block devices and NICs.
    before = json.loads(args.serial.with_suffix('.command.json').read_text())
    placement = json.loads(args.serial.with_suffix('.affinity.json').read_text())
    pins, helpers = placement['vcpu_cpus'], placement['helper_cpus']
    if not placement['measurement_start'] or not placement['measurement_end']:
        raise RuntimeError('missing Tunix placement verification')
    validate_pins(pins, helpers, host_topology())
    files = library_files([args.program], {})
    files['lx-performance'] = args.program
    archive = initramfs(
        work,
        args.kernel,
        """
ulimit -c 0
exec </dev/ttyS0
echo 'LX reference ready'
read -r command
test "$command" = run
export GLIBC_TUNABLES=glibc.cpu.hwcaps=SHSTK:glibc.cpu.x86_shstk=on
setpriv --nnp /lx-performance reference
poweroff -f
""",
        drivers=('8250',),
        files=[(path, dest) for dest, path in files.items()],
    )
    if digest(work / 'initroot/lx-performance') != workload:
        raise RuntimeError('benchmark image changed between guests')
    endpoint = work / 'qmp'
    cmd = ['taskset', '-c', ','.join(map(str, helpers)), args.qemu, '-accel', 'kvm']
    for flag in ('-machine', '-cpu', '-smp', '-m', '-overcommit'):
        if flag in before:
            cmd.extend((flag, before[before.index(flag) + 1]))
    cmd.extend(
        [
            '-nodefaults',
            '-display',
            'none',
            '-monitor',
            'none',
            '-nic',
            'none',
            '-serial',
            'stdio',
            '-kernel',
            args.kernel,
            '-initrd',
            archive,
            '-append',
            'console=ttyS0 rdinit=/init panic=-1',
            '-no-reboot',
            '-no-shutdown',
            '-S',
            '-qmp',
            f'unix:{endpoint},server=on,wait=off',
        ]
    )
    log.with_suffix('.command.json').write_text(json.dumps(cmd, default=str, indent=2) + '\n')
    with (
        log.open('wb') as output,
        subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT) as vm,
    ):
        try:
            with closing(Qmp(endpoint, vm)) as qmp:
                placement = pin_vcpus(qmp, vm, pins, helpers)
                qmp.command('cont')
                deadline = time.monotonic() + 60
                # Some KVM workers inherit a vCPU mask when created during
                # boot. Let init block on serial before beginning the sample.
                while b'LX reference ready' not in log.read_bytes():
                    if vm.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f'Linux reference did not boot, see {log}')
                    time.sleep(0.02)
                placement['moved_helpers'] = pin_helpers(vm, placement)
                placement['measurement_start'] = verify_affinity(vm, placement)
                vm.stdin.write(b'run\n')
                vm.stdin.flush()
                while qmp.command('query-status')['running']:
                    if time.monotonic() >= deadline:
                        raise RuntimeError(f'Linux benchmark timed out, see {log}')
                    time.sleep(0.1)
                placement['after'] = verify_affinity(vm, placement)
                qmp.command('quit')
            if vm.wait(timeout=10):
                raise RuntimeError(f'Linux reference failed, see {log}')
        finally:
            if vm.poll() is None:
                vm.kill()
    log.with_suffix('.affinity.json').write_text(json.dumps(placement, indent=2) + '\n')
    return sample(log.read_text(errors='replace'), 'linux')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('program', type=Path)
    parser.add_argument('serial', type=Path)
    args = parser.parse_args()
    report = args.serial.with_suffix('.comparison.json')
    report.unlink(missing_ok=True)
    workload = json.loads(args.serial.with_suffix('.timings.json').read_text())['workload']
    log = args.serial.read_text(errors='replace')
    times = {role: sample(log, role) for role in ('native', 'worker')}
    with tempfile.TemporaryDirectory(dir=args.program.parent) as tmp:
        times['linux'] = linux(args, Path(tmp), args.serial.with_suffix('.reference.log'), workload)
    if not times['native'].keys() == times['worker'].keys() == times['linux'].keys():
        raise ValueError('inconsistent comparison workloads')
    result = dict(workload=workload, linux_kernel=digest(args.kernel), median_ns=times)
    report.write_text(json.dumps(result, indent=2) + '\n')
    print('Operation (ns)       Tunix      Worker       Linux')
    for op in times['native']:
        print(f"{op:12} " + ''.join(f"{row[op]:12.3f}" for row in times.values()))


if __name__ == "__main__":
    main()
