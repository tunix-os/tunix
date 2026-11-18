#!/usr/bin/env python3
"""Run a pinned, qualified whole-service baseline and retain raw evidence."""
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


def parse(output, required):
    configs = [line for line in output.splitlines() if line.startswith('service-bench-config ')]
    if len(configs) != 1 or 'service-bench: FAILED' in output:
        raise ValueError('missing/duplicate configuration or guest failure')
    config = dict(field.split('=', 1) for field in configs[0].split()[1:])
    bit = {'mwaitx': 1, 'waitpkg': 2}[required]
    if (config['hardware'] != required or int(config['cpus']) != 2 or
            int(config['tsc_hz']) <= 0 or not int(config['features']) & bit or
            not int(config['usable']) & bit or int(config['samples']) != 5 or
            int(config['iterations']) != 128 or int(config['warmup']) != 32 or
            int(config['workers']) != 2 or int(config['batch']) != 4 or
            int(config['header_bytes']) != 80):
        raise ValueError('unqualified backend or unexpected benchmark geometry')
    groups = collections.defaultdict(list)
    for line in output.splitlines():
        if not line.startswith('service-bench '):
            continue
        fields = dict(field.split('=', 1) for field in line.split()[1:])
        mode, transport, case = fields.pop('mode'), fields.pop('transport'), fields.pop('case')
        row = {key: int(value) for key, value in fields.items()}
        if (any(value < 0 for value in row.values()) or row['requests'] != 128 or
                row['ns'] <= 0 or
                not 0 < row['peak_requests'] <= row['depth'] + (8 if case == 'mixed' else 0) or
                not 0 < row['p50_ns'] <= row['p95_ns'] <= row['p99_ns'] <= row['max_ns']):
            raise ValueError('invalid sample counters/timing')
        expected_bytes = 128 * (160 + (row['bytes'] if transport == 'copied' else 0))
        if row['client_tx_bytes'] != expected_bytes or row['client_rx_bytes'] != expected_bytes:
            raise ValueError('unexpected steady-state control/payload byte counts')
        if mode == required and (row['worker_hardware'] <= 0 or any(
                row[who + '_pauses'] for who in ('client', 'worker', 'dispatcher', 'busy'))):
            raise ValueError('hardware sample lacks worker execution or fell back to PAUSE')
        if mode == 'park' and any(row[who + '_' + counter]
                                  for who in ('client', 'worker', 'dispatcher', 'busy')
                                  for counter in ('hardware', 'pauses')):
            raise ValueError('PARK sample used a brief wait')
        if case == 'mixed' and (row['busy_measured_requests'] <= 0 or row['compute_batches'] <= 0):
            raise ValueError('mixed workload lacks overlapping progress')
        groups[(mode, transport, row['bytes'], row['depth'], case)].append(row)
    expected = {(mode, transport, size, depth, 'isolated')
                for mode in ('auto', 'park', required)
                for transport in ('copied', 'shared')
                for size in (64, 1024, 65536) if transport == 'shared' or size <= 1024
                for depth in (1, 8)}
    expected |= {(mode, transport, 1024, 1, 'mixed')
                 for mode in ('auto', 'park', required) for transport in ('copied', 'shared')}
    if set(groups) != expected:
        raise ValueError('missing or unexpected workloads')
    rows = []
    for (mode, transport, size, depth, case), samples in sorted(groups.items()):
        if sorted(row['sample'] for row in samples) != list(range(5)):
            raise ValueError('missing/duplicate samples')
        rows.append(dict(mode=mode, transport=transport, bytes=size, depth=depth, case=case,
                         samples=samples,
                         median_ns_per_request=statistics.median(r['ns']/128 for r in samples),
                         median_p99_ns=statistics.median(r['p99_ns'] for r in samples),
                         median_requests_s=statistics.median(128*1e9/r['ns'] for r in samples)))
    return config, rows


def parse_dependency(output, required):
    def record(prefix):
        lines = [line for line in output.splitlines() if line.startswith(prefix)]
        if len(lines) != 1:
            raise ValueError('missing/duplicate dependency record: ' + prefix)
        fields = dict(part.split('=', 1) for part in lines[0][len(prefix):].split())
        return {key: int(value) for key, value in fields.items()}
    if 'service-demo: FAILED' in output or 'service-demo: passed' not in output:
        raise ValueError('dependency guest failure')
    config = record('dependency-bench-config ')
    execution = record('dependency-bench-execution ')
    queue = record('service-demo: dependency queue ')
    timing = record('service-demo: dependency timing ')
    bit = {'mwaitx': 1, 'waitpkg': 2}[required]
    if (config['cpus'] != 2 or config['tsc_hz'] <= 0 or
            not config['features'] & bit or config['usable'] & 3 != bit or
            execution['front_hardware'] <= 0 or execution['leaf_hardware'] <= 0 or
            execution['pauses'] != 0):
        raise ValueError('unqualified dependency hardware execution')
    if not 0 <= config.get('competitors', 0) <= 6:
        raise ValueError('invalid competitor count')
    if (config['warmup'], config['measured']) not in ((0, 16), (32, 128)):
        raise ValueError('unsupported dependency workload')
    if queue['samples'] != 2 * config['measured'] or timing['samples'] != 2 * config['measured']:
        raise ValueError('incomplete dependency sample population')
    for record_, phases in ((queue, ('queue', 'publish')), (timing, ('wait', 'retire'))):
        if any(value < 0 for value in record_.values()):
            raise ValueError('negative dependency counter')
        for phase in phases:
            if not 0 <= record_[phase + '_max_ns'] <= record_[phase + '_ns']:
                raise ValueError('invalid dependency timing')
    worker = record('dependency-worker ')
    if (worker['claims'] != 2 * (config['warmup'] + config['measured']) or
        not 0 <= worker['last_wake_overlap_ns'] <= worker['queue_ns'] or
        not 0 <= worker['busy_at_accept'] <= worker['claims']):
        raise ValueError('invalid leaf worker attribution')
    wakes = []
    for line in output.splitlines():
        if line.startswith('dependency-wake '):
            row = {k: int(v) for k, v in (part.split('=', 1) for part in line.split()[1:])}
            if (any(v < 0 for v in row.values()) or row['samples'] > row['runnable_samples'] or
                    row['max_ns'] > row['ns']):
                raise ValueError('invalid scheduler wake attribution')
            wakes.append(row)
    if sorted(row['participant'] for row in wakes) != [0, 1, 2, 3]:
        raise ValueError('missing/duplicate scheduler wake participants')
    return config, [dict(execution=execution, queue=queue, timing=timing, worker=worker, wakes=wakes)]


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vcpu-cpus', default='1,2')
    parser.add_argument('--helper-cpus', default='0,3')
    parser.add_argument('--require-backend', choices=('waitpkg', 'mwaitx'), default='waitpkg')
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpu-pm', action='store_true')
    parser.add_argument('--dependency', action='store_true')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / 'results.json').unlink(missing_ok=True)
    command = [sys.executable, str(ROOT / 'tools/smoke.py'), '--disk', str(args.disk),
               '--accel', 'kvm', '--cpu', args.cpu, '--cpus', '2', '--timeout', '240',
               '--expect', 'userspace: service benchmarks passed',
               '--expect-any', 'service-bench: FAILED',
               '--require', 'userspace: service benchmarks passed',
               '--vcpu-cpus', args.vcpu_cpus, '--helper-cpus', args.helper_cpus,
               '--affinity-report', str(args.output / 'affinity.json'),
               '--pin-checkpoint', 'service-bench: placement checkpoint',
               '--pin-measurement-start', 'service-bench-config']
    if args.dependency:
        replacements = {'userspace: service benchmarks passed': 'service-demo: passed',
                        'service-bench: FAILED': 'service-demo: FAILED',
                        'service-bench: placement checkpoint': 'dependency-bench: placement checkpoint',
                        'service-bench-config': 'dependency-bench-config'}
        command = [replacements.get(part, part) for part in command]
        command.extend(['--memory', '512M'])
    if args.cpu_pm:
        command.append('--cpu-pm')
    source_paths = subprocess.check_output(
        ['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], cwd=ROOT
    ).decode().split('\0')
    from build_profile import capture
    metadata = dict(command=command, build_profile=capture(args.disk), host=platform.uname()._asdict(),
                    host_cpu=Path('/proc/cpuinfo').read_text().split('\n\n', 1)[0],
                    source_sha256={name: hashlib.sha256((ROOT/name).read_bytes()).hexdigest()
                                   for name in source_paths if name and (ROOT/name).is_file()},
                    revision=subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT,
                                                     text=True).strip(),
                    diff=subprocess.check_output(['git', 'diff'], cwd=ROOT, text=True),
                    image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(),
                    qemu=subprocess.check_output([str(QEMU), '--version'], text=True).splitlines()[0],
                    qemu_revision=subprocess.check_output(['git', '-C', str(ROOT/'qemu'),
                                                           'rev-parse', 'HEAD'], text=True).strip(),
                    note='Guest elapsed time includes validation, release and clock reads. '
                         'Latencies end at ordered client collection. Client counters cover '
                         '128 measured requests; server counters cover setup, 32 warmup requests, '
                         '128 measured requests and loop shutdown. Worker values sum two threads. '
                         'Scheduled guest time is not host residency. Pool/snapshot sizes are '
                         'configured backing sizes, not total resident-memory high-water marks. '
                         'Mixed mode reports sparse-client latency/throughput under an eight-request '
                         'busy client and unrelated computation. Busy counters cover its lifetime; '
                         'busy_measured_requests counts eight-request batch publications inside the '
                         'sparse interval; boundary attribution can differ by one batch. '
                         'Transport send/recv/poll attempts and transferred record bytes are counted; '
                         'these exclude clock, futex, allocator and setup-client syscalls, and '
                         'are not total memory-copy or page-fault counts.')
    if args.dependency:
        metadata['note'] = 'AUTO two-service workload; warmup and measured counts are recorded in guest configuration. Phase totals include clock overhead; not scheduler wake-to-run or steady-state throughput.'
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    result = subprocess.run(command, capture_output=True, text=True)
    output = result.stdout + result.stderr
    (args.output / 'serial.log').write_text(output)
    if result.returncode:
        raise SystemExit(output)
    config, rows = (parse_dependency if args.dependency else parse)(output, args.require_backend)
    metadata['affinity'] = json.loads((args.output/'affinity.json').read_text())
    if not metadata['affinity']['verified']:
        raise SystemExit('affinity verification did not complete')
    (args.output/'results.json').write_text(
        json.dumps(dict(config=config, results=rows, metadata=metadata), indent=2) + '\n')
    if args.dependency:
        print(json.dumps(rows[0], indent=2))
        return
    for row in rows:
        print(f"{row['mode']:7} {row['case']:8} {row['transport']:6} bytes={row['bytes']:5} depth={row['depth']} "
              f"{row['median_requests_s']:.0f} requests/s p99={row['median_p99_ns']:.0f} ns")


if __name__ == '__main__':
    main()
