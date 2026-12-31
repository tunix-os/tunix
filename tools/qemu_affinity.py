# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Validated Linux host CPU topology and paused-QEMU thread placement."""
import json
import os
from pathlib import Path
import socket
import time


def cpu_list(value):
    """Parse Linux cpulist syntax; reject duplicates instead of silently merging."""
    result = []
    for part in value.split(','):
        bounds = part.split('-')
        if len(bounds) not in (1, 2) or any(not b.isdecimal() for b in bounds):
            raise ValueError(f'invalid CPU list: {value}')
        begin, end = int(bounds[0]), int(bounds[-1])
        if end < begin:
            raise ValueError(f'reversed CPU range: {part}')
        result.extend(range(begin, end + 1))
    if len(set(result)) != len(result):
        raise ValueError('CPU list contains duplicates')
    return result


def host_topology(root=Path('/sys/devices/system/cpu'), allowed=None):
    allowed = set(os.sched_getaffinity(0) if allowed is None else allowed)
    online = set(cpu_list((root / 'online').read_text().strip()))
    rows = []
    for cpu in sorted(online & allowed):
        directory = root / f'cpu{cpu}'
        topology = directory / 'topology'
        caches = []
        for cache in (directory / 'cache').glob('index*'):
            if (cache / 'type').read_text().strip() not in ('Data', 'Unified'):
                continue
            caches.append((int((cache / 'level').read_text()), cache))
        if not caches:
            raise ValueError(f'CPU {cpu}: no data/unified cache topology')
        level, cache = max(caches, key=lambda item: item[0])
        rows.append(dict(cpu=cpu,
                         package=int((topology / 'physical_package_id').read_text()),
                         core=int((topology / 'core_id').read_text()),
                         siblings=cpu_list((topology / 'thread_siblings_list').read_text().strip()),
                         llc_level=level,
                         llc_cpus=cpu_list((cache / 'shared_cpu_list').read_text().strip()),
                         llc_size=(cache / 'size').read_text().strip()))
    if not rows:
        raise ValueError('no permitted online CPUs')
    by_cpu = {row['cpu']: row for row in rows}
    for row in rows:
        for field in ('siblings', 'llc_cpus'):
            if row['cpu'] not in row[field]:
                raise ValueError(f'invalid self membership: CPU {row["cpu"]} {field}')
            for peer in row[field]:
                if peer in by_cpu and set(by_cpu[peer][field]) != set(row[field]):
                    raise ValueError(f'inconsistent {field}: CPU {row["cpu"]} and {peer}')
    return rows


def plan(rows, count, domains, smt=False):
    """One or two hardware threads per core, reserving whole helper cores."""
    threads = 2 if smt else 1
    if domains < 1 or count < domains * threads or count % (domains * threads):
        raise ValueError('vCPU count must be a positive multiple of LLC domains')
    groups = {}
    for row in rows:
        group = groups.setdefault(tuple(row['llc_cpus']), {})
        group.setdefault((row['package'], row['core']), row)
    if len(groups) < domains:
        raise ValueError('not enough host LLC domains')
    # Leave the first core in each selected domain free for host/helper work.
    candidates = [(llc, sorted(cores.values(), key=lambda row: row['cpu']))
                  for llc, cores in sorted(groups.items())
                  if len(cores) > count // (domains * threads)]
    if len(candidates) < domains:
        raise ValueError('not enough separate cores after reserving helper cores')
    selected = candidates[:domains]
    allowed = {row['cpu'] for row in rows}
    pins = []
    for _, cores in selected:
        for row in cores[1:1 + count // (domains * threads)]:
            siblings = sorted(set(row['siblings']) & allowed)
            if len(siblings) < threads:
                raise ValueError('not enough permitted SMT siblings on selected core')
            pins.extend(siblings[:threads])
    # Use the same reserved cores across single/split-LLC profiles, so changing
    # vCPU placement does not also change the helper CPU placement.
    housekeeping = sorted({cpu for cores in groups.values()
                           for cpu in min(cores.values(), key=lambda row: row['cpu'])['siblings']
                           if cpu in allowed})
    if not housekeeping:
        raise ValueError('no separate helper cores')
    return dict(vcpu_cpus=pins, helper_cpus=housekeeping,
                topology=f'{count},sockets=1,dies={domains},cores={count // (domains * threads)},threads={threads}',
                host_llcs=[list(llc) for llc, _ in selected],
                note=f'{threads} vCPU(s) per physical core; host tasks are not isolated.')


def sdk_benchmark_args(cpus):
    """Match one LLC and one physical core per guest CPU in timed SDK runs."""
    placement = plan(host_topology(), cpus, 1)
    return ['--sdk-benchmark',
            '--vcpu-pins', ','.join(map(str, placement['vcpu_cpus'])),
            '--helper-cpus', ','.join(map(str, placement['helper_cpus']))]


class Qmp:
    def __init__(self, path, process, timeout=10):
        self.connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.connection.settimeout(timeout)
        self.stream = None
        try:
            deadline = time.monotonic() + timeout
            while True:
                try:
                    self.connection.connect(str(path))
                    break
                except (FileNotFoundError, ConnectionRefusedError):
                    if process.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError('QEMU did not open QMP')
                    time.sleep(.02)
            self.stream = self.connection.makefile('rwb')
            greeting = self._read()
            if 'QMP' not in greeting:
                raise RuntimeError('invalid QMP greeting')
            self.command('qmp_capabilities')
        except BaseException:
            self.close()
            raise

    def _read(self):
        line = self.stream.readline()
        if not line:
            raise RuntimeError('QMP disconnected')
        return json.loads(line)

    def command(self, name, arguments=None):
        request = {'execute': name}
        if arguments is not None:
            request['arguments'] = arguments
        self.stream.write(json.dumps(request).encode() + b'\n')
        self.stream.flush()
        while True:
            reply = self._read()
            if 'error' in reply:
                raise RuntimeError(reply['error'])
            if 'return' in reply:
                return reply['return']

    def close(self):
        if self.stream is not None:
            self.stream.close()
        self.connection.close()


def validate_pins(pins, helpers, rows):
    available = {row['cpu'] for row in rows}
    if not pins or len(set(pins)) != len(pins):
        raise ValueError('vCPU CPUs must be nonempty and unique')
    if not helpers or len(set(helpers)) != len(helpers):
        raise ValueError('helper CPUs must be nonempty and unique')
    if not (set(pins) | set(helpers)) <= available:
        raise ValueError('CPU assignment exceeds permitted online CPUs')
    siblings = {cpu for row in rows if row['cpu'] in pins for cpu in row['siblings']}
    if siblings & set(helpers):
        raise ValueError('helper CPUs share a physical core with a vCPU')


def pin_vcpus(qmp, process, pins, helpers, *, place_render_helpers=False):
    if qmp.command('query-status')['running']:
        raise RuntimeError('vCPU pinning requires QEMU started with -S')
    cpus = sorted(qmp.command('query-cpus-fast'), key=lambda row: row['cpu-index'])
    if [row['cpu-index'] for row in cpus] != list(range(len(pins))):
        raise ValueError('QMP vCPU count differs from the requested mapping')
    tids = [row['thread-id'] for row in cpus]
    if len(set(tids)) != len(tids):
        raise RuntimeError('QMP returned duplicate vCPU thread IDs')
    tasks = Path(f'/proc/{process.pid}/task')
    for tid, cpu in zip(tids, pins):
        if not (tasks / str(tid)).is_dir():
            raise RuntimeError('vCPU thread does not belong to this QEMU process')
        os.sched_setaffinity(tid, {cpu})
    record = dict(vcpus=cpus, vcpu_cpus=pins, helper_cpus=helpers)
    if place_render_helpers:
        record["renderer_setup_moves"] = pin_helpers(process, record)
    record['before'] = verify_affinity(process, record)
    return record


def verify_affinity(process, record):
    expected = {row['thread-id']: {cpu}
                for row, cpu in zip(record['vcpus'], record['vcpu_cpus'])}
    result = []
    for task in sorted(Path(f'/proc/{process.pid}/task').iterdir(), key=lambda p: int(p.name)):
        tid = int(task.name)
        try:
            actual = set(os.sched_getaffinity(tid))
            name = (task / 'comm').read_text().strip()
        except (ProcessLookupError, FileNotFoundError):
            if tid in expected:
                raise RuntimeError('vCPU disappeared during affinity verification')
            continue  # A transient helper may exit between listing and inspection.
        target = expected.get(tid, set(record['helper_cpus']))
        if actual != target:
            raise RuntimeError(f'QEMU thread {tid} ({name}): affinity {sorted(actual)}, expected {sorted(target)}')
        result.append(dict(tid=tid, name=name, cpus=sorted(actual)))
    if not set(expected) <= {row['tid'] for row in result}:
        raise RuntimeError('missing vCPU during affinity verification')
    return result


def pin_helpers(process, record):
    """Rehome helpers created during firmware boot, before measured work starts."""
    vcpus = {row['thread-id'] for row in record['vcpus']}
    moved = []
    for task in Path(f'/proc/{process.pid}/task').iterdir():
        tid = int(task.name)
        if tid in vcpus:
            continue
        try:
            previous = sorted(os.sched_getaffinity(tid))
            if previous != sorted(record['helper_cpus']):
                name = (task/'comm').read_text().strip()
                os.sched_setaffinity(tid, record['helper_cpus'])
                moved.append(dict(tid=tid, name=name, previous=previous))
        except (ProcessLookupError, FileNotFoundError):
            continue
    return moved
