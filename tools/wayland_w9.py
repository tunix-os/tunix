# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Join native desktop W9 timestamps and retain background-work accounting."""
import json
import re

from wayland_latency_summary import summarize


def work_rows(text, case, expected):
    name = 'org.tunix.W9.' + case
    workers = [list(map(int, row.split())) for row in re.findall(
        rf'^W9WORK {re.escape(name)} (.*)$', text, re.MULTILINE)]
    if [row[0] for row in workers] != list(range(expected)) or any(
            not (0 < cpu <= elapsed and units and batches)
            for _, elapsed, cpu, units, batches in workers):
        raise RuntimeError(f'incomplete competing-work evidence for {case}')
    return [dict(worker=worker, elapsed_ns=elapsed, cpu_ns=cpu, units=units,
                 batches=batches, units_per_second=units * 1e9 / elapsed)
            for worker, elapsed, cpu, units, batches in workers]


def collect(text, output, loads, count, cpus, trace, animation=0):
    work = {}
    for case in (f'{app}-{load}' for app in ('gui', 'terminal') for load in loads):
        expected = cpus if case.endswith(('-cpu', '-render')) else 0 if case.endswith('-idle') else 1
        work[case] = work_rows(text, case, expected)
        if trace:
            collect_timing(text, output, case, 'org.tunix.W9.' + case, count)
    (output / 'w9-work.json').write_text(json.dumps(work, indent=2) + '\n')
    if animation:
        collect_animation(text, output, animation)


def collect_animation(text, output, count):
    cases = {}
    for shape in ('window', 'fullscreen'):
        header = re.search(rf'^W9ANIM {shape} (\d+) (\d+) (\d+) (\d+) (\d+)$',
                           text, re.MULTILINE)
        rows = [tuple(map(int, item)) for item in re.findall(
            rf'^W9SWAP {shape} (\d+) (\d+)$', text, re.MULTILINE)]
        if not header or [index for index, _ in rows] != list(range(1, count + 1)):
            raise RuntimeError(f'incomplete EGL animation evidence for {shape}')
        width, height, refresh, wall, cpu = map(int, header.groups())
        swaps = [elapsed for _, elapsed in rows]
        if not (width and height and wall == sum(swaps) and 0 < cpu <= wall):
            raise RuntimeError(f'inconsistent EGL animation evidence for {shape}')
        cases[shape] = dict(width=width, height=height, refresh=refresh or None, count=count,
                            frames_per_second=count * 1e9 / wall, cpu_ns_per_frame=cpu / count,
                            slow_swaps=sum(elapsed * refresh > 1.5e9 for elapsed in swaps) if refresh else None,
                            intervals_ns=swaps, swap_interval=summarize(swaps))
    (output / 'w9-animation.json').write_text(json.dumps(cases, indent=2) + '\n')


def terminal_frames(text, reads):
    """Join PTY reads to one distinct dispatch and surface commit each.

    Unlike an application window, a terminal outlives the client and also
    presents command lines. Discard unrelated commits by timestamp, never
    by skipping a guessed number of typed characters.
    """
    frames = iter(re.findall(r'^W9FRAME tty (.*)$', text, re.MULTILINE))
    result = []
    for position, (ordinal, received) in enumerate(reads, 1):
        for line in frames:
            row = list(map(int, line.split()))
            _, _, dispatch, commit, *_ = row
            if commit < received:
                continue
            if dispatch > received:
                break
            result.append(row)
            break
        if len(result) != position:
            raise RuntimeError(f'no terminal frame for PTY read {ordinal}')
    return result


def collect_timing(text, output, case, name, count):
    def rows(tag):
        lines = re.findall(rf'^{tag} {re.escape(name)} (.*)$', text, re.MULTILINE)
        samples = [list(map(int, line.split())) for line in lines]
        if [sample[0] for sample in samples] != list(range(1, count + 65)):
            raise RuntimeError(f'incomplete {tag} sequence for {case}')
        return samples[64:]

    stages = {}
    terminal = case.startswith('terminal-')
    client = rows('W9READ' if terminal else 'W9CLIENT')
    frame = terminal_frames(text, client) if terminal else rows('W9FRAME')
    for f, c in zip(frame, client, strict=True):
        _, input_ms, dispatch, commit, uploaded, paint, present, export, retired = f
        if terminal:
            _, received = c
            # The shell and both PTY transfers run outside the compositor.
            stages.setdefault('desktop_to_pty_read', []).append(received - dispatch)
            stages.setdefault('pty_read_to_commit', []).append(commit - received)
        else:
            _, received, submitted = c
            stages.setdefault('desktop_to_client', []).append(received - dispatch)
            stages.setdefault('client_commit', []).append(submitted - received)
            stages.setdefault('client_to_desktop', []).append(commit - submitted)
        # wl_keyboard's modulo-32-bit ms stamp truncates the input clock.
        input_to_seat = ((dispatch // 1000000 - input_ms) & 0xffffffff) * 1000000
        for label, value in (
                ('input_stamp_to_desktop', input_to_seat),
                ('upload_and_commit', uploaded - commit),
                ('commit_to_paint', paint - uploaded),
                ('compose', present - paint),
                ('export', export - present),
                ('driver_present', retired - export),
                ('desktop_to_retired', retired - dispatch)):
            stages.setdefault(label, []).append(value)
    (output / f'{case}-guest.json').write_text(json.dumps(
        dict(frame=frame, client=client, timings={k: summarize(v) for k, v in stages.items()}),
        indent=2) + '\n')
