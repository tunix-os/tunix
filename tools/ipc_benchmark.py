#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Retain native IPC round-trip samples and VM configuration."""
import argparse
import collections
import hashlib
import json
from pathlib import Path
import platform
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
QEMU = ROOT / 'build/tools/qemu-build/qemu-system-x86_64'

def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cpus', type=int, default=2)
    parser.add_argument('--topology', help='guest -smp layout')
    parser.add_argument('--vcpu-cpus', help='ordered host CPU assignment')
    parser.add_argument('--helper-cpus', help='host CPU assignment for QEMU helpers')
    args = parser.parse_args()
    if args.cpus < 2:
        parser.error('native wait benchmarking requires at least two guest CPUs')
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output/'results.json').unlink(missing_ok=True)
    command = [sys.executable, str(ROOT / 'tools/smoke.py'), '--disk', str(args.disk),
               '--accel', 'kvm', '--cpu', 'host,migratable=off', '--native-wait',
               '--cpus', str(args.cpus), '--timeout', '240',
               '--expect', 'userspace: IPC benchmarks passed']
    if args.topology:
        command += ['--topology', args.topology]
    if args.vcpu_cpus or args.helper_cpus:
        if not args.vcpu_cpus or not args.helper_cpus:
            parser.error('both vCPU and helper CPU lists are required')
        command += ['--vcpu-cpus', args.vcpu_cpus, '--helper-cpus', args.helper_cpus,
                    '--affinity-report', str(args.output/'affinity.json'),
                    '--pin-checkpoint', 'ipc-bench: placement checkpoint',
                    '--pin-measurement-start', 'ipc-bench-config']
    result = subprocess.run(command, capture_output=True, text=True)
    output = result.stdout + result.stderr
    (args.output / 'serial.log').write_text(output)
    if result.returncode:
        raise SystemExit(output)
    groups = collections.defaultdict(list)
    for line in output.splitlines():
        if not line.startswith('ipc-bench '):
            continue
        fields = dict(item.split('=', 1) for item in line.split()[1:])
        key = (fields.pop('transport'), fields.pop('domain'), int(fields.pop('bytes')))
        groups[key].append({k: int(v) for k, v in fields.items()})
    if len(groups) != 25:
        raise SystemExit('missing IPC workloads')
    rows = []
    for (transport, domain, size), samples in groups.items():
        if sorted(row['sample'] for row in samples) != list(range(9)):
            raise SystemExit('missing/duplicate samples')
        rows.append(dict(transport=transport, domain=domain, bytes=size, samples=samples,
                         median_roundtrip_ns=statistics.median(r['ns']/r['roundtrips'] for r in samples),
                         median_p99_ns=statistics.median(r['p99_ns'] for r in samples)))
    throughput_groups = collections.defaultdict(list)
    for line in output.splitlines():
        if not line.startswith('ipc-throughput '):
            continue
        fields = dict(item.split('=', 1) for item in line.split()[1:])
        key = (fields.pop('transport'), int(fields.pop('bytes')))
        throughput_groups[key].append({k: int(v) for k, v in fields.items()})
    if len(throughput_groups) != 4:
        raise SystemExit('missing throughput workloads')
    throughput = []
    for (transport, size), samples in throughput_groups.items():
        if sorted(row['sample'] for row in samples) != list(range(9)):
            raise SystemExit('missing/duplicate throughput samples')
        throughput.append(dict(transport=transport, bytes=size, samples=samples,
            median_mib_s=statistics.median(size*r['messages']*1e9/r['ns']/1048576 for r in samples)))
    fanin = []
    for line in output.splitlines():
        if line.startswith('ipc-fanin '):
            fields = dict(item.split('=', 1) for item in line.split()[1:])
            transport = fields.pop('transport')
            fanin.append(dict(transport=transport, **{k: int(v) for k, v in fields.items()}))
    if sorted(row['sample'] for row in fanin) != list(range(9)):
        raise SystemExit('missing/duplicate fan-in samples')
    source_paths = subprocess.check_output(
        ['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], cwd=ROOT
    ).decode().split('\0')
    source_hashes = {name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
                     for name in source_paths if name and (ROOT / name).is_file()}
    cpuinfo = Path('/proc/cpuinfo').read_text().split('\n\n', 1)[0]
    from build_profile import capture
    metadata = dict(command=command, build_profile=capture(args.disk), host=platform.uname()._asdict(),
                    host_cpu=cpuinfo, source_sha256=source_hashes,
                    revision=subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip(),
                    diff=subprocess.check_output(['git', 'diff'], cwd=ROOT, text=True),
                    image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(),
                    qemu=subprocess.check_output([str(QEMU), '--version'], text=True).splitlines()[0],
                    qemu_revision=subprocess.check_output(['git', '-C', str(ROOT/'qemu'), 'rev-parse', 'HEAD'], text=True).strip(),
                    note='Virtualized round-trip wall time, including scheduling and clock-read overhead; not one-way latency.')
    if args.vcpu_cpus:
        metadata['affinity'] = json.loads((args.output/'affinity.json').read_text())
        if not metadata['affinity']['verified']:
            raise SystemExit('affinity verification did not complete')
    (args.output/'results.json').write_text(json.dumps(dict(results=rows, throughput=throughput, fanin=fanin, metadata=metadata), indent=2)+'\n')
    for row in rows:
        print(f"{row['transport']:7} {row['domain']:7} {row['bytes']:4} bytes "
              f"{row['median_roundtrip_ns']:.0f} ns/roundtrip p99 {row['median_p99_ns']:.0f} ns")
    for row in throughput:
        print(f"throughput {row['transport']:10} {row['bytes']:4} bytes {row['median_mib_s']:.1f} MiB/s")
    return 0

if __name__ == '__main__':
    sys.exit(main())
