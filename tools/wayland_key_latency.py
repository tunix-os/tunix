# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Measure PS/2 driver entry to a Wayland keyboard callback on guest clocks."""
import argparse
from bisect import bisect_right
from collections import Counter
import json
import math
from pathlib import Path
import random
import re
import time

from wayland_latency_summary import summarize
from wayland_w9 import work_rows


ORIGIN = 'irq-handler-entry'
WARMUP = 64
BATCH = 12  # Retain every byte and normalized report in Tunix's per-CPU trace.
DECISIONS = {6: 'selected', 7: 'deferred', 12: 'idle', 13: 'dispatch-protection',
             14: 'fair-eligibility', 15: 'virtual-deadline', 16: 'realtime'}
KEYS = {
    # QEMU name: (evdev key, translated scan set 1, raw scan set 2)
    'w': (17, 0x11, 0x1d),
    'a': (30, 0x1e, 0x1c),
    's': (31, 0x1f, 0x1b),
    'd': (32, 0x20, 0x23),
}


def inject(monitor, samples, pattern, seed=1, *, before=None, after=None, pointer=False):
    rng = random.Random(seed)
    order = [rng.choice(tuple(KEYS)) for _ in range(samples + WARMUP)]
    batch_size = 8 if pointer else BATCH
    for base in range(0, len(order), batch_size):
        if before:
            before()
        for i, name in enumerate(order[base:base + batch_size]):
            if pattern == 'paced':
                time.sleep(rng.uniform(.007, .020))
            elif i % 6 == 0:
                time.sleep(.012)
            else:
                time.sleep(.0008)
            if pointer:
                # Relative mouse motion shares the signed input worker and
                # seat transport with the keyboard. Keep the pointer near
                # its starting position without clicking or changing focus.
                step = 1 if (base + i) % 2 == 0 else -1
                monitor.command('input-send-event', {'events': [{
                    'type': 'rel', 'data': {'axis': 'x', 'value': step},
                }]})
            for down in (True, False):
                monitor.command('input-send-event', {'events': [{
                    'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}},
                }]})
                if down:
                    time.sleep(.001)
        # Leave separate batches quiet while the runner reads the trace.
        time.sleep(.035)
        if after:
            after()
    return order


def decode_bytes(raw, order):
    observed = [byte for _, byte in raw]
    set1 = [byte for key in order for byte in (KEYS[key][1], KEYS[key][1] | 0x80)]
    set2 = [byte for key in order for byte in (KEYS[key][2], 0xf0, KEYS[key][2])]
    if observed == set1:
        return 'set-1', [stamp for stamp, _ in raw]
    if observed == set2:
        # Break is available to the driver only when its final byte arrives.
        return 'set-2', [stamp for i, (stamp, _) in enumerate(raw) if i % 3 != 1]
    raise ValueError(f'PS/2 sequence mismatch: received {len(raw)} bytes for {len(order)} presses'
                     f' (first bytes {observed[:12]!r}, expected {set1[:12]!r} or {set2[:12]!r})')


def latency_stats(samples):
    ordered = sorted(samples)
    stats = summarize(ordered)
    stats.update(p999_ms=ordered[math.ceil(.999 * len(ordered)) - 1] / 1e6,
                 max_ms=ordered[-1] / 1e6,
                 over_1ms=sum(value > 1000000 for value in ordered),
                 over_4ms=sum(value > 4000000 for value in ordered))
    return stats


def collect(text, output, case, workers, order, raw, stages=None, forwards=None, wakeups=None, decisions=None, receives=(), placements=(), unsafe_returns=()):
    name = case.removeprefix('keys-')
    edge_rows = [tuple(map(int, row.split())) for row in re.findall(
        rf'^KEYAPP {re.escape(name)} (.*)$', text, re.M)]
    expected = [(i * 2 + 1 + edge, KEYS[key][0], 1 - edge)
                for i, key in enumerate(order) for edge in range(2)]
    if [r[:3] for r in edge_rows] != expected:
        raise ValueError(f'{case}: incomplete or reordered client edges ({len(edge_rows)} received)')
    scan_set, received = decode_bytes(raw, order)
    samples = [dict(origin=ORIGIN, ordinal=i // 2 + 1, key=code, pressed=bool(state),
                    kernel_ns=start, client_ns=stamp, latency_ns=stamp - start)
               for i, (start, (_, code, state, stamp)) in enumerate(zip(received, edge_rows, strict=True))]
    if any(r['latency_ns'] < 0 for r in samples):
        raise ValueError(f'{case}: nonmonotonic guest timestamps')
    measured = samples[WARMUP * 2:]
    wanted = workers if name == 'cpu' else int(name in ('io', 'gpu'))
    report = dict(origin=ORIGIN, scan_set=scan_set, sample_count=len(measured) // 2,
                  press=latency_stats([r['latency_ns'] for r in measured if r['pressed']]),
                  release=latency_stats([r['latency_ns'] for r in measured if not r['pressed']]),
                  workers=work_rows(text, case, wanted))
    (output / f'{case}.json').write_text(json.dumps(report, indent=2) + '\n')
    with (output / f'{case}.jsonl').open('w') as stream:
        for row in samples:
            print(json.dumps(row), file=stream)
    if stages or forwards is not None:
        collect_tunix_stages(output, case, stages, samples, forwards, wakeups, decisions, receives,
                             placements, unsafe_returns)
    print(f'{case} key-down: {report["press"]}', flush=True)
    return report


def measure_tunix_keys(args, process, affinity, qmp, qtest, case, samples):
    from interactive_fixture import (input_events, input_trace, key_cursors, kick_counts,
                                     profile_pages, read_profile_rows)
    from qemu_affinity import Qmp, pin_helpers, verify_affinity

    kernel = args.disk.parent.parent / 'kernel/tunix.elf'
    cpus = args.build_cpus
    pages = profile_pages(qtest, kernel, cpus)
    raw = []
    stages = {}
    wakeups = {}
    decisions = {}
    receives = []
    placements = {}
    unsafe_returns = {}
    ps2_reports = set()
    previous = None

    def before():
        nonlocal previous
        previous = key_cursors(qtest, kernel, cpus)

    def after():
        # The trace ring tracks only input. Read it during the quiet interval
        # and discard a snapshot if an input stage completes while we read.
        for _ in range(4):
            before_read = key_cursors(qtest, kernel, cpus)
            rows = read_profile_rows(qtest, pages)
            if before_read == key_cursors(qtest, kernel, cpus):
                batch = []
                for value, when, wake, dispatch, phase, cpu in input_events(previous, input_trace(rows)):
                    if phase == 5:
                        batch.append((when, value - 1))
                    elif phase == 10:
                        ps2_reports.add(value)
                        stages.setdefault(value, {})[0] = when
                        wakeups.setdefault(value, {})[0] = (wake, dispatch)
                    elif phase < 3:
                        stages.setdefault(value, {})[phase] = when
                        if phase < 2:
                            wakeups.setdefault(value, {})[phase] = (wake, dispatch)
                    elif phase == 8:
                        stages.setdefault(value, {})[phase] = when
                    elif phase == 9:
                        receives.append((when, wake, dispatch))
                    elif phase in DECISIONS:
                        decisions[value] = (when, DECISIONS[phase])
                    elif phase == 11:
                        placements[value] = (when, wake, dispatch >> 32, dispatch & 0xffffffff, cpu)
                    elif phase == 17:
                        unsafe_returns[value] = when
                raw.extend(sorted(batch, key=lambda item: item[0]))
                return
        raise RuntimeError('input trace changed during the quiet interval')

    pin_helpers(process, affinity)
    affinity['measurement_start'] = verify_affinity(process, affinity)
    first_kicks = kick_counts(qtest, pages)
    monitor = Qmp(qmp, process)
    try:
        order = inject(monitor, samples, args.tvvt_key_latency, args.key_seed,
                       before=before, after=after, pointer=args.tvvt_key_pointer)
    finally:
        monitor.close()
    affinity['measurement_end'] = verify_affinity(process, affinity)
    last_kicks = kick_counts(qtest, pages)
    (args.output / f'{case}-kicks.json').write_text(json.dumps(
        {kind: last_kicks[kind] - begin for kind, begin in first_kicks.items()}, indent=2) + '\n')
    if args.tvvt_key_pointer:
        reports = sum(0 in event for event in stages.values())
        if reports < 2 * len(order) + len(order) // 4:
            raise ValueError('mixed keyboard run did not deliver enough pointer reports')
    if ps2_reports:
        stages = {key: event for key, event in stages.items() if key in ps2_reports}
    (args.output / f'{case}-affinity.json').write_text(json.dumps(affinity, indent=2))
    (args.output / f'{case}-driver.json').write_text(json.dumps(
        dict(origin=ORIGIN, order=order, raw=raw, stages=[stages[k] for k in sorted(stages)],
             wakeups=[wakeups.get(k, {}) for k in sorted(stages)],
             decisions=[decisions.get(k) for k in sorted(stages)],
             receives=sorted(receives),
             placements=[placements.get(k) for k in sorted(stages)],
             unsafe_returns=[unsafe_returns.get(k) for k in sorted(stages)],
             seed=args.key_seed, pattern=args.tvvt_key_latency, pointer=args.tvvt_key_pointer)))


def collect_tunix_stages(output, case, stages, rows, forwards, wakeups, decisions, receives,
                         placements, unsafe_returns):
    """Explain the key-down tail using the already captured scheduler trace."""
    if forwards is not None:
        presses = [r for r in rows if r['pressed']]
        if len(forwards) != len(presses) or any(
                r['key'] != code or not r['kernel_ns'] <= ns <= r['client_ns']
                for r, (code, ns, *_) in zip(presses, forwards)):
            raise ValueError(f'{case}: incomplete or mismatched compositor dispatch')
    if stages is None or len(rows) != len(stages):
        if forwards is not None:
            raise ValueError(f'{case}: incomplete report chain')
        return  # Other input traffic can appear in the scheduler trace.
    samples = []
    receive_times = [stamp for stamp, _, _ in receives]
    for row, event in zip(rows, stages, strict=True):
        if not row['pressed'] or row['ordinal'] <= WARMUP:
            continue
        times = [row['kernel_ns'], *(event.get(str(i), 0) for i in range(3)), row['client_ns']]
        if times != sorted(times):
            if forwards is not None:
                raise ValueError(f'{case}: nonmonotonic report chain')
            return  # Use a breakdown only for an unambiguous, complete chain.
        split = {}
        if forwards is not None:
            _, forward, *timing = forwards[row['ordinal'] - 1]
            if forward < times[3]:
                raise ValueError(f'{case}: publication after compositor dispatch')
            split = dict(publish_to_forward=forward - times[3], forward_to_callback=times[4] - forward)
            if timing:
                received, flushing, *frame = timing
                if not times[3] <= received <= forward:
                    raise ValueError(f'{case}: seat receive outside publication to compositor interval')
                split['seat_receive_to_forward'] = forward - received
                if flushing and forward <= flushing <= times[4]:
                    split.update(forward_to_flush=flushing - forward, flush_to_callback=times[4] - flushing)
        event_index = (row['ordinal'] - 1) * 2
        if decisions and decisions[event_index]:
            decision, reason = decisions[event_index]
            if isinstance(reason, bool):  # P0 captures recorded only a selected bit.
                reason = 'selected' if reason else 'deferred'
            wake, dispatch = wakeups[event_index]['1']
            if times[1] <= wake <= decision <= dispatch <= times[2]:
                split.update(input_wake_to_check=decision - wake,
                             input_check_to_dispatch=dispatch - decision,
                             input_selected=reason in ('selected', 'idle'), input_decision=reason)
        if placements and placements[event_index]:
            placed, thread, cpu, destination, fetch_cpu = placements[event_index]
            wake, dispatch = wakeups[event_index]['1']
            if times[1] <= wake <= placed <= dispatch <= times[2]:
                split.update(input_thread=thread, input_fetch_cpu=fetch_cpu,
                             input_destination_cpu=destination, input_dispatch_cpu=cpu,
                             input_wake_to_placement=placed - wake,
                             input_placement_to_dispatch=dispatch - placed)
                if unsafe_returns and unsafe_returns[event_index]:
                    unsafe = unsafe_returns[event_index]
                    if placed <= unsafe <= dispatch:
                        split['input_unsafe_return_after_placement'] = unsafe - placed
        sent = event.get('8')
        if sent and forwards is not None:
            if not times[3] <= sent <= forward:
                raise ValueError(f'{case}: seat send outside publication to compositor interval')
            split.update(publish_to_seat_send=sent - times[3], seat_send_to_forward=forward - sent)
            if timing:
                if sent > received:
                    raise ValueError(f'{case}: seat receive preceded the send')
                split['seat_send_to_receive'] = received - sent
                index = bisect_right(receive_times, received) - 1
                if index >= 0 and receive_times[index] >= sent:
                    _, wake, dispatch = receives[index]
                    split['compositor_runnable'] = max(0, min(received, dispatch) - max(sent, wake))
                if frame:
                    frame_start, frame_end, *dependencies = frame
                    if dependencies:
                        frame_cpu, present, exported, retired = dependencies
                        split['last_frame_cpu'] = frame_cpu
                        if frame_cpu and frame_end - frame_start >= frame_cpu:
                            split['last_frame_off_cpu'] = frame_end - frame_start - frame_cpu
                        if frame_start <= present <= exported <= retired <= frame_end:
                            split['seat_wait_in_export'] = max(0, min(received, exported) - max(sent, present))
                            split['seat_wait_in_present'] = max(0, min(received, retired) - max(sent, exported))
                    split['seat_wait_in_last_frame'] = max(0, min(received, frame_end) -
                                                           max(sent, frame_start))
        if wakeups:
            # Count only the overlap with this event. A worker may have been
            # running already, or a previous notification may have woken it.
            wakes = wakeups[event_index]
            for phase, name in enumerate(('driver_runnable', 'input_runnable')):
                if str(phase) in wakes:
                    wake, dispatch = wakes[str(phase)]
                    split[name] = max(0, min(times[phase + 1], dispatch) - max(times[phase], wake))
        samples.append(dict(ordinal=row['ordinal'], irq_to_callback=row['latency_ns'],
                            driver_to_report=times[1] - times[0],
                            report_to_fetch=times[2] - times[1],
                            decode_and_publish=times[3] - times[2],
                            publish_to_client=times[4] - times[3], **split))
    (output / f'{case}-stages.json').write_text(json.dumps(samples))
    slow = [row for row in samples if row['irq_to_callback'] > 1_000_000]
    placed = [row for row in samples if 'input_destination_cpu' in row]
    overlap_fields = ('seat_send_to_receive', 'seat_wait_in_last_frame', 'seat_wait_in_export',
                      'seat_wait_in_present', 'compositor_runnable', 'input_runnable')
    report = dict(
        joined=len(samples), slow_keys=len(slow), decisions=Counter(
            row['input_decision'] for row in samples if 'input_decision' in row),
        placement_samples=len(placed), dispatch_cpu_changes=sum(
            row['input_destination_cpu'] != row['input_dispatch_cpu'] for row in placed),
        unsafe_returns=sum('input_unsafe_return_after_placement' in row for row in placed),
        slow_interval_totals_ns={field: sum(row.get(field, 0) for row in slow)
                                 for field in overlap_fields},
    )
    if forwards is not None:
        # A pending seat packet is asynchronous. Its overlap with the last
        # frame's synchronous operations is distinct from a known runnable
        # worker's delay. Neither span identifies a blocked client/worker
        # pair and neither is evidence of priority inversion on its own.
        intervals = ('input_runnable', 'compositor_runnable',
                     'seat_wait_in_export', 'seat_wait_in_present')
        report['dependency_screen'] = {
            field: dict(observed=sum(field in row for row in samples),
                        overlaps=sum(row.get(field, 0) > 0 for row in samples),
                        over_1ms=sum(row.get(field, 0) > 1_000_000 for row in samples),
                        max_ns=max((row.get(field, 0) for row in samples), default=0))
            for field in intervals
        }
    (output / f'{case}-attribution.json').write_text(json.dumps(report, indent=2) + '\n')


def collect_tunix(text, output, loads, workers, trace_forwards=False):
    forwards = [tuple(map(int, row.split())) for row in re.findall(r'^W9KEY (\d+ \d+ \d+(?: \d+ \d+){0,4})$', text, re.M)]
    if [r[0] for r in forwards] != list(range(1, len(forwards) + 1)):
        raise ValueError('incomplete compositor key trace')
    offset = 0
    for load in loads:
        case = 'keys-' + load
        trace = json.loads((output / f'{case}-driver.json').read_text())
        if trace.get('origin') != ORIGIN:
            raise ValueError('incompatible Tunix trace origin')
        end = offset + len(trace['order'])
        segment = [r[1:] for r in forwards[offset:end]] if trace_forwards else None
        collect(text, output, case, workers, trace['order'], trace['raw'], trace.get('stages'), segment,
                trace.get('wakeups'), trace.get('decisions'), trace.get('receives', ()),
                trace.get('placements', ()), trace.get('unsafe_returns', ()))
        offset = end
    if trace_forwards and len(forwards) != offset:
        raise ValueError('wrong number of compositor key forwards')


def collect_linux(text, output, load, workers, order):
    entries = re.search(r'^# entries-in-buffer/entries-written: (\d+)/(\d+)', text, re.M)
    if not entries or entries[1] != entries[2]:
        raise ValueError('incomplete Linux tracefs capture')
    # The tracefs mono clock and the client's CLOCK_MONOTONIC have the
    # same origin. Parse the decimal trace timestamp without floating point.
    raw, handler_to_byte = [], []
    active = {}
    for cpu, seconds, fraction, event, fields in re.findall(
            r'\[(\d+)\][^\n]*?\s(\d+)\.(\d{1,9}): (ps2_irq|ps2_byte): ([^\n]*)', text):
        ns = int(seconds) * 10**9 + int(fraction.ljust(9, '0'))
        if event == 'ps2_irq':
            active[cpu] = ns
            continue
        match = re.search(r'\bdata=(0x[0-9a-f]+|\d+)', fields)
        # Linux i8042_handle_data reads one byte per IRQ on this device.
        if cpu not in active or not match:
            raise ValueError('scan byte without its controller IRQ entry')
        start = active.pop(cpu)
        raw.append((start, int(match[1], 0)))
        handler_to_byte.append(ns - start)
    (output / 'irq-to-serio.json').write_text(json.dumps(summarize(handler_to_byte)) + '\n')
    return collect(text, output, 'keys-' + load, workers, order, raw)


def main():
    parser = argparse.ArgumentParser(description='Pool samples from repeats of one keyboard workload')
    parser.add_argument('samples', type=Path, nargs='+')
    args = parser.parse_args()
    origins = set()
    pressed, released = [], []
    for path in args.samples:
        with path.open() as source:
            for line in source:
                sample = json.loads(line)
                origins.add(sample.get('origin', 'legacy-byte'))
                if sample['ordinal'] > WARMUP:
                    (pressed if sample['pressed'] else released).append(sample['latency_ns'])
    if len(origins) != 1:
        parser.error('input files have different timing origins')
    print(json.dumps(dict(origin=origins.pop(), press_count=len(pressed), release_count=len(released),
                          press=latency_stats(pressed), release=latency_stats(released)), indent=2))


if __name__ == '__main__':
    main()
