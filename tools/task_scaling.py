#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Pinned guest task-population, lifecycle, timer and process/pipe qualification."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from qemu_affinity import host_topology, plan

ROOT = Path(__file__).resolve().parents[1]


def memory_state():
    values = {}
    for line in Path('/proc/meminfo').read_text().splitlines():
        key, value = line.split(':', 1)
        values[key] = int(value.split()[0]) * 1024
    for line in Path('/proc/vmstat').read_text().splitlines():
        key, value = line.split()
        if key in ('pswpin', 'pswpout'):
            values[key] = int(value)
    return values


def source_hashes():
    names = subprocess.check_output(['git', 'ls-files', '--cached', '--others', '--exclude-standard'], cwd=ROOT, text=True).splitlines()
    return {name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
            for name in sorted(set(names)) if (ROOT / name).is_file()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--populations', nargs='+', type=int, default=[256, 1024, 4096, 16384, 65536])
    parser.add_argument('--cpus', type=int, default=12)
    parser.add_argument('--domains', type=int, default=2)
    parser.add_argument('--smt', action='store_true')
    parser.add_argument('--compare-placement', action='store_true',
                        help='Alternate same-LLC, split-LLC and same-LLC SMT placements per repeat')
    parser.add_argument('--memory-gib', type=int, default=32)
    parser.add_argument('--rounds', type=int, default=2)
    parser.add_argument('--repeats', type=int, default=1)
    parser.add_argument('--timeout', type=int, default=1800)
    args = parser.parse_args()
    if any(n < 256 or n > 65536 for n in args.populations) or not 1 <= args.memory_gib <= 32:
        parser.error('populations must be 256..65536; memory must be 1..32 GiB')
    if args.rounds < 2 or args.repeats < 1:
        parser.error('at least two rounds and one repeat are required')
    if not os.access('/dev/kvm', os.R_OK | os.W_OK):
        parser.error('/dev/kvm is not readable/writable in this host session')
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    topology = host_topology()
    placement = plan(topology, args.cpus, args.domains, args.smt)
    placements = [('selected', placement)]
    if args.compare_placement:
        placements = [(name, plan(topology, args.cpus, domains, smt))
                      for name, domains, smt in [('same-llc', 1, False),
                                                  ('split-llc', 2, False),
                                                  ('same-llc-smt', 1, True)]]
    manifest = dict(placements=placements, completed=False, host=topology, placement=placement,
                    source_hashes=source_hashes(), config=vars(args).copy(), runs=[], samples=[],
                    note='Pinned KVM guest wall-clock measurements, not host CPU residency. Queue timing includes instrumentation overhead.')
    manifest['config']['output'] = str(args.output)
    manifest['revision'] = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    def save():
        (args.output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    def run(label, command):
        print(label, flush=True)
        before = memory_state()
        started = time.monotonic()
        with (args.output / (label + '.log')).open('w') as log:
            result = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
        after = memory_state()
        swapped = any(after[key] != before[key] for key in ('pswpin', 'pswpout'))
        manifest['runs'].append(dict(label=label, command=command, returncode=result.returncode,
                                     elapsed_seconds=time.monotonic() - started,
                                     host_memory_before=before, host_memory_after=after,
                                     host_swapping=swapped))
        save()
        if result.returncode:
            raise SystemExit(f'FAIL: {args.output / (label + ".log")}')
    cpu = 'host,migratable=off,enforce=on'
    if 'AuthenticAMD' in Path('/proc/cpuinfo').read_text():
        cpu += ',topoext=on'
    for population in args.populations:
        build = args.output / f'guest-{population}'
        run(f'build-{population}', ['make', '-j8', 'disk', 'check-gpr', f'BUILD_DIR={build}',
            'SCHED_POLICY=eevdf', 'SELF_TESTS=0', 'SCHED_DEBUG=0', 'PERF_TESTS=1',
            f'TASK_SCALE_COUNT={population}', f'TASK_SCALE_ROUNDS={args.rounds}',
            f'TASK_THREAD_LIMIT={max(512, population + 128)}', 'TASK_PROCESS_LIMIT=512',
            f'TASK_MEMORY_MIB={args.memory_gib * 1024}'])
        disk = build / 'images/tunix.img'
        digest = hashlib.sha256(disk.read_bytes()).hexdigest()
        from build_profile import capture
        manifest.setdefault("build_profiles", {})[str(population)] = capture(disk)
        for repeat in range(args.repeats):
            for placement_name, placement in (placements if repeat % 2 == 0 else reversed(placements)):
                if memory_state()['MemAvailable'] < (args.memory_gib + 4) * 1024**3:
                    raise SystemExit('Insufficient available host RAM for guest plus 4-GiB headroom; no VM launched')
                label = f'guest-{population}-{placement_name}-sample-{repeat}'
                report = args.output / (label + '-affinity.json')
                run(label, [sys.executable, str(ROOT / 'tools/smoke.py'), '--disk', str(disk),
                    '--accel', 'kvm', '--cpu', cpu, '--cpu-pm', '--cpus', str(args.cpus),
                    '--topology', placement['topology'], '--memory', f'{args.memory_gib}G',
                    '--timeout', str(args.timeout), '--expect', f'task-scale complete population={population}',
                    '--require', 'Hello world from userspace (ring 3)!',
                    '--vcpu-cpus', ','.join(map(str, placement['vcpu_cpus'])),
                    '--helper-cpus', ','.join(map(str, placement['helper_cpus'])),
                    '--affinity-report', str(report), '--pin-checkpoint', 'task-scale checkpoint',
                    '--pin-measurement-start', 'task-scale measurement-start'])
                if hashlib.sha256(disk.read_bytes()).hexdigest() != digest:
                    raise SystemExit('Benchmark image changed during measurement')
                rows = []
                for line in (args.output / (label + '.log')).read_text().splitlines():
                    if line.startswith('task-scale '):
                        rows.append({key: int(value) if value.isdecimal() else value
                                     for key, value in re.findall(r'(\w+)=([^\s]+)', line)})
                manifest['samples'].append(dict(label=label, population=population, repeat=repeat, placement=placement_name,
                                                 disk_sha256=digest, measurements=rows,
                                                 affinity_report=str(report)))
                save()
    manifest['completed'] = True
    save()
    print(f'PASS: guest task scaling: {args.output}')


if __name__ == '__main__':
    main()
