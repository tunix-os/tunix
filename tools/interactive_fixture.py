# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Pinned, sequential CPU-local request-length sweeps on a disposable disk."""
from functools import lru_cache
from itertools import groupby
import hashlib
import json
from pathlib import Path
import re
import socket
import struct
import subprocess
import time
from iommu_test import qmp_commands
from qemu_affinity import host_topology, pin_helpers, verify_affinity
from terminal_fixture import Keyboard, has_shell_prompt


def configure_topology(command, pins):
    rows = {row['cpu']: row for row in host_topology()}
    def cache(cpu):
        return tuple(sorted(rows[cpu]['llc_cpus']))

    def core(cpu):
        return tuple(sorted(rows[cpu]['siblings']))

    sockets = [[(identity, list(siblings)) for identity, siblings in groupby(cpus, core)]
               for _, cpus in groupby(pins, cache)]
    cores = {len(socket) for socket in sockets}
    threads = {len(siblings) for socket in sockets for _, siblings in socket}
    identities = [identity for socket in sockets for identity, _ in socket]
    if (len(cores) != 1 or len(threads) != 1 or len(pins) != len(set(pins)) or
            len(identities) != len(set(identities)) or len(sockets) != len({cache(cpu) for cpu in pins})):
        raise ValueError('pins must describe equal LLC domains with ordered, equal-sized cores')
    command[command.index('-smp') + 1] = (
        f'{len(pins)},sockets={len(sockets)},cores={cores.pop()},threads={threads.pop()}')
    if 'AuthenticAMD' in Path('/proc/cpuinfo').read_text():
        command[command.index('-cpu') + 1] += ',topoext=on'


@lru_cache(maxsize=4)
def head_address(kernel):
    symbols = subprocess.check_output(['nm', '-S', str(kernel)], text=True)
    match = re.search(r'^([0-9a-f]+) 0*8 B tunix_profile_head$', symbols, re.M)
    if not match:
        raise ValueError('missing scheduler profile directory')
    return int(match[1], 16) - 0xffffffff80000000


def profile_pages(qtest, kernel, cpus):
    head, = read_physical(qtest, [(head_address(kernel), 8)])
    address, = struct.unpack('<Q', head)
    rows = []
    seen = set()
    for _ in range(cpus):
        if not address or address in seen:
            raise ValueError('incomplete scheduler profile directory')
        seen.add(address)
        header, = read_physical(qtest, [(address, 32)])
        following, *pages = struct.unpack('<4Q', header)
        if pages[0] != address or any(not p or p % 4096 for p in pages):
            raise ValueError('invalid scheduler profile page')
        rows.append(pages)
        address = following
    if address:
        raise ValueError('scheduler profile CPU count mismatch')
    return rows


def read_physical(qtest, ranges):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(5)
        sock.connect(str(qtest))
        with sock.makefile('rwb') as stream:
            results = []
            for base, size in ranges:
                stream.write(f'read {base:#x} {size:#x}\n'.encode())
                stream.flush()
                reply = stream.readline().decode().split()
                if len(reply) != 2 or reply[0] != 'OK':
                    raise RuntimeError('scheduler profile read failed')
                data = bytes.fromhex(reply[1].removeprefix('0x'))
                if len(data) != size:
                    raise ValueError('short scheduler profile read')
                results.append(data)
            return results


def read_profile_rows(qtest, pages):
    data = read_physical(qtest, [(p, 4096) for row in pages for p in row])
    return [b''.join(data[i:i+3]) for i in range(0, len(data), 3)]


def kick_counts(qtest, pages):
    aligned = [(row[0] + 40, 24) for row in pages]
    aligned += [(row[0] + 136, 16) for row in pages]
    data = read_physical(qtest, aligned)
    kicks = zip(*(struct.unpack('<3Q', item) for item in data[:len(pages)]), strict=True)
    dispatch = zip(*(struct.unpack('<2Q', item) for item in data[len(pages):]), strict=True)
    return dict(zip(('local', 'outstanding', 'timer', 'dispatches', 'remote_ipis'),
                    map(sum, (*kicks, *dispatch)), strict=True))


def input_trace(rows):
    return b''.join(row[128:128+11072] for row in rows)


def snapshot(qmp, qtest, kernel, cpus):
    qmp_commands(qmp, [('stop', {})])
    try:
        pages = profile_pages(qtest, kernel, cpus)
        rows = read_profile_rows(qtest, pages)
        return dict(wake_placement=b''.join(row[64:128] for row in rows),
                    interactive_trace=input_trace(rows))
    finally:
        qmp_commands(qmp, [('cont', {})])


def key_cursors(qtest, kernel, cpus):
    # No input is injected until all cursors have been read. These aligned
    # single-writer counters need no simultaneous snapshot. Stopping vCPUs
    # here would distort the first keystrokes under CPU competition.
    pages = profile_pages(qtest, kernel, cpus)
    return [struct.unpack('<Q', value)[0] for value in
            read_physical(qtest, [(row[0] + 128, 8) for row in pages])]


def input_events(cursors, trace):
    for cpu, cursor in enumerate(cursors):
        offset = cpu * 11072
        written, = struct.unpack_from('<Q', trace, offset)
        for index in range(max(cursor, written-256), written):
            key, when, wake, dispatch, phase, origin = struct.unpack_from(
                '<4Q2I', trace, offset + 792 + (index % 256) * 40)
            if origin != cpu or phase > 17:
                raise ValueError('invalid sampled input event')
            yield key, when, wake, dispatch, phase, cpu


def input_chains(cursors, trace, phases=5):
    events = {}
    for key, when, wake, dispatch, phase, cpu in input_events(cursors, trace):
        if phase < phases:
            events.setdefault(key, {})[phase] = [when, cpu, wake, dispatch]
    chains = []
    for key, event in events.items():
        if any(i not in event for i in range(phases)):
            continue
        stages = [event[i] for i in range(phases)]
        if any(b[0] < a[0] for a, b in zip(stages, stages[1:])):
            raise ValueError('nonmonotonic input trace')
        chains.append(dict(sequence=key, stages=stages))
    return chains


def profile(before, after):
    placement = before['wake_placement']
    cpus = len(placement) // 64
    delta = [v-u for (u,), (v,) in zip(struct.iter_unpack('<Q', placement),
                                       struct.iter_unpack('<Q', after['wake_placement']), strict=True)]
    rows, cursors = [], []
    for cpu in range(cpus):
        offset = cpu * 11072
        old = struct.unpack_from('<99Q', before['interactive_trace'], offset)
        new = struct.unpack_from('<99Q', after['interactive_trace'], offset)
        cursors.append(old[0])
        diff = [v-u for u, v in zip(old, new)]
        rows.append(dict(dispatches=diff[1], remote_ipis=diff[2], timer_lateness=diff[3:35],
                         deferred_timer=diff[35:67], wake_dispatch=diff[67:99]))
    return dict(wake_delta=delta, cpu=rows, input_chains=input_chains(cursors, after['interactive_trace']))


def wait_for(serial, start, marker):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        text = serial.read_bytes()[start:]
        if marker in text:
            return text
        time.sleep(.0001)
    raise RuntimeError(f'missing console marker {marker!r}: {text[-200:]!r}')


def type_command(qmp, line):
    # HMP sendkey sleeps in the general display fixture. Native QMP gives each
    # make/break pair a short gap without adding that delay to the benchmark.
    for char in line + '\n':
        key = Keyboard.punctuation.get(char, char)
        keys = []
        if char in Keyboard.shifted:
            keys.append({'type': 'qcode', 'data': 'shift'})
            key = Keyboard.shifted[char]
        keys.append({'type': 'qcode', 'data': key})
        qmp_commands(qmp, [('send-key', {'keys': keys, 'hold-time': 1})])
        time.sleep(.009)


def guest_command(qmp, serial, line, expected):
    start = serial.stat().st_size
    type_command(qmp, line)
    deadline = time.monotonic() + 75
    while time.monotonic() < deadline:
        text = serial.read_bytes()[start:].decode(errors='replace')
        if has_shell_prompt(text):
            if expected not in text:
                raise RuntimeError('scheduler command failed: ' + text)
            return text
        time.sleep(.025)
    raise RuntimeError('scheduler command timeout: ' + text[-800:])


def key_echo(qmp, serial, qtest, kernel, tracing, cpus):
    start = serial.stat().st_size
    type_command(qmp, '/bin/sched-interactive echo')
    wait_for(serial, start, b'echo probe ready')
    previous = key_cursors(qtest, kernel, cpus) if tracing else None
    times = []
    for i in range(32):
        key = 'x' if i % 2 else 'z'
        start = serial.stat().st_size
        begin = time.monotonic_ns()
        qmp_commands(qmp, [('send-key', {'keys': [{'type': 'qcode', 'data': key}], 'hold-time': 1})])
        wait_for(serial, start, key.encode())
        times.append(time.monotonic_ns() - begin)
        time.sleep(.015)
    details = (dict(input_chains=input_chains(previous, snapshot(qmp, qtest, kernel, cpus)['interactive_trace']))
               if tracing else None)
    Keyboard(qmp).key('ret')
    wait_for(serial, start, b'echo probe passed')
    wait_for(serial, start, b'tunix$ ')
    return times, details


def exercise(qmp, qtest, serial, process, affinity, output, disk, placement_only=False, tracing=True, http_port=None, keys_only=False):
    text = serial.read_text(errors='replace')
    if 'clock: common source=validated-TSC' not in text:
        raise RuntimeError('scheduler latency requires qualified common TSC')
    root = re.search(r'root: (\S+) root active;', text)
    if not root:
        raise RuntimeError('cannot identify mounted root filesystem')
    filesystem = root.group(1)
    host = {r['cpu']: r for r in host_topology()}
    pins = affinity['vcpu_cpus']
    cpus = len(pins)
    for cpu, pin in enumerate(pins):
        siblings = sum(1 << index for index, peer in enumerate(pins) if peer in host[pin]['siblings'])
        llc = sum(1 << index for index, peer in enumerate(pins) if peer in host[pin]['llc_cpus'])
        if not re.search(rf'topology: CPU={cpu} .*siblings=0x{siblings:x} LLC=0x{llc:x} .*cache-known=1', text):
            raise RuntimeError('guest topology differs from pinned host topology')
    kernel = disk.parent.parent / 'kernel/tunix.elf'
    from build_profile import capture
    metadata = dict(build=capture(disk), kernel_sha256=hashlib.sha256(kernel.read_bytes()).hexdigest(),
                    tracing=tracing, filesystem=filesystem, host=host_topology(), vcpus=affinity['vcpu_cpus'],
                    helpers=affinity['helper_cpus'])
    (output / 'scheduler-profile.json').write_text(json.dumps(metadata, indent=2))
    pin_helpers(process, affinity)
    backend = 'mwaitx' if 'AuthenticAMD' in Path('/proc/cpuinfo').read_text() else 'waitpkg'
    guest_command(qmp, serial, '/bin/sched-interactive qualify',
                  'scheduler qualification passed backend=' + backend)
    records = []
    if http_port:
        # Pair each policy with the same verified host payload and interleave
        # trials to cover warm caches without always favoring one setting.
        for ms in (5, 1, 1, 5, 5, 1):
            before = verify_affinity(process, affinity)
            guest_command(qmp, serial, f'sysctl kern.sched.request_ns={ms * 1000000}',
                          f'kern.sched.request_ns = {ms * 1000000}')
            text = guest_command(qmp, serial, '/bin/sched-interactive download '
                                 f'http://10.0.2.2:{http_port}/image.iso',
                                 'scheduler interactive probe passed')
            rows = [line.strip() for line in text.splitlines() if line.startswith('sched-')]
            if len(rows) != 5 or not rows[-1].startswith('sched-download'):
                raise RuntimeError('missing transfer overlap measurements: ' + text)
            records.append(dict(filesystem=filesystem, request_ns=ms * 1000000, rows=rows, before=before,
                                after=verify_affinity(process, affinity)))
            (output / 'scheduler-download.json').write_text(json.dumps(records, indent=2))
        return
    # Rotate all treatments; 0 denotes 5 ms with short-burst classification enabled.
    orders = ((5, 2, 1, 0, -1), (2, 0, -1, 5, 1), (-1, 1, 5, 0, 2))
    if placement_only:
        orders = ((1, -1), (-1, 1), (1, -1))
        if cpus == 4:
            orders = ((1, -1, -2), (-2, 1, -1), (-1, -2, 1))
    for order in orders:
        for ms in order:
            ns = (1 if ms < 0 else ms or 5) * 1000000
            idle_wake = -ms if ms < 0 else 0
            for key, value in [('request_ns', ns), ('short_bursts', int(ms == 0)),
                               ('idle_wake', idle_wake)]:
                name = 'kern.sched.' + key
                guest_command(qmp, serial, f'sysctl {name}={value}', f'{name} = {value}')
            before = verify_affinity(process, affinity)
            details, rows = None, []
            if not keys_only:
                previous = snapshot(qmp, qtest, kernel, cpus) if tracing else None
                text = guest_command(qmp, serial, '/bin/sched-interactive', 'scheduler interactive probe passed')
                rows = [line.strip() for line in text.splitlines() if line.startswith('sched-')]
                if len(rows) != 40:
                    raise RuntimeError('incomplete scheduler probe: ' + text)
                details = profile(previous, snapshot(qmp, qtest, kernel, cpus)) if tracing else None
            echo, key_profile = key_echo(qmp, serial, qtest, kernel, tracing, cpus)
            if tracing and len(key_profile['input_chains']) != 32:
                raise RuntimeError('missing correlated input publications')
            after = verify_affinity(process, affinity)
            records.append(dict(filesystem=filesystem, request_ns=ns, adaptive=not ms, before=before, after=after, rows=rows,
                                idle_wake=idle_wake, profile=details, key_profile=key_profile, key_echo_ns=echo))
            (output / 'scheduler.json').write_text(json.dumps(records, indent=2))


def summarize(path):
    """Median of within-run p99s; skipped releases and least progress stay visible."""
    from collections import defaultdict
    from statistics import median
    groups = defaultdict(list)
    for trial in json.loads(Path(path).read_text()):
        # Older runs predate ext4 and called the mixed-writer bit 'ext2'.
        policy = (trial['request_ns'], trial['adaptive'], trial['idle_wake'],
                  trial.get('filesystem', 'ext2'))
        groups[policy].append(trial)
    for policy, trials in groups.items():
        print(f'request_ns={policy[0]} adaptive={int(policy[1])} idle_wake={int(policy[2])} '
              f'filesystem={policy[3]} runs={len(trials)}')
        workloads = defaultdict(list)
        for trial in trials:
            samples = {}
            for line in trial['rows']:
                kind, *fields = line.split()
                row = dict(field.split('=', 1) for field in fields)
                writer = int(row['writer'] if 'writer' in row else row['ext2'])
                key = (int(row['hz']), int(row['competitors']), writer, int(row.get('surface', 0)))
                if row.get('phase') == 'roundtrip':
                    samples[key] = int(row['p99_us'])
                elif kind == 'sched-frames':
                    workloads[key].append((samples[key], int(row['skipped']), int(row['least'])))
        for (hz, competitors, disk, surface), values in workloads.items():
            p99, skipped, least = zip(*values)
            print(f'  {hz} Hz competitors={competitors} writer={disk} surface={surface} '
                  f'p99_ms={median(p99)/1000:.2f} skipped_total={sum(skipped)} '
                  f'least_iterations={min(least)}')

        # Keep each trial as the unit of comparison, including for the key path.
        # Nearest-rank p95 is the 31st of 32 ordered observations.
        phases = ('report-fetch', 'fetch-publish', 'publish-consume', 'consume-output')
        key_tails = defaultdict(list)
        for trial in trials:
            detail = trial.get('key_profile')
            if not detail:
                continue
            chains = [item['stages'] for item in detail['input_chains']]
            for i, label in enumerate(phases):
                delays = sorted(chain[i + 1][0] - chain[i][0] for chain in chains)
                key_tails[label].append(delays[(95 * len(delays) - 1) // 100])
        for label, tails in key_tails.items():
            print(f'  key {label} p95_ms={median(tails) / 1e6:.3f}')


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=summarize.__doc__)
    parser.add_argument('results', type=Path)
    summarize(parser.parse_args().results)
