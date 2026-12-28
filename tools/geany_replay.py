# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check Geany's project replay through guest content and RFB pixels."""
import json
import re
import time

from wayland_latency import damage_region
from wayland_latency_summary import summarize


EDITOR_BACKGROUND = bytes((42, 57, 81))
EDITOR_TEXT = bytes((243, 249, 231))
EDIT = 'p1tunix'


def viewport(frame):
    width, height, pixels = frame
    if pixels.count(EDITOR_TEXT) < 128:
        return None
    stride = width * 3
    for y in range(height - 200):
        row = pixels[y * stride:(y + 1) * stride]
        x = row.find(EDITOR_BACKGROUND * 96)
        if x >= 0 and not x % 3:
            # Search the left edge of the editor; a glyph can interrupt the
            # first long background run in a populated row.
            x = row.index(EDITOR_BACKGROUND)
            return width, x, y, pixels
    return None


def replay(fixture):
    shell = fixture.keyboard
    pipeline = (
        'sleep 1 | sleep 1 & job=$!; sleep .1; '
        'row=$(workload show "$job"); echo "P6GEANY pipeline $row" >> "$LATENCY_REPORT"; wait "$job"; '
        if fixture.geany.startswith('compile') else '')
    fixture.keyboard.type_text(
        pipeline +
        f'/usr/libexec/tunix/geany-replay {fixture.geany}'
        ' && printf "\\033[48;2;22;77;144m            \\033[0m\\n"\n')
    fixture.expect((83, 20, 109), minimum=128, timeout=30)

    def until(predicate):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            raw = fixture.frame()
            frame = viewport(raw)
            if frame and predicate(frame):
                return frame, time.monotonic_ns()
        fixture.capture_path.write_bytes(
            f'P6\n{raw[0]} {raw[1]}\n255\n'.encode() + raw[2])
        raise RuntimeError('Geany viewport did not respond')

    start = time.monotonic_ns()
    shell.key('ret')
    _, ready = until(lambda _: True)
    shell.key('ctrl-q')
    fixture.expect((92, 47, 133), minimum=128, timeout=15)
    shell.key('ret')
    frame, _ = until(lambda _: True)
    if fixture.geany.startswith('compile'):
        # Keep the editor open across a build boundary before the short edit sequence.
        time.sleep(1)
    _, x, y, _ = frame
    line = (x // 3, y + 2, 460, 36)
    page = (x // 3, y + 48, 840, 150)
    shell.key('ctrl-home')
    shell.key('end')

    edits = []
    with damage_region(fixture.work / 'graphics.sock', line) as (pixels, until_difference, _):
        for char in EDIT:
            before = bytes(pixels)
            start_edit = time.monotonic_ns()
            shell.key(char)
            edits.append(until_difference(before, 60) - start_edit)

    shell.key('home')
    shell.key('shift-end')
    fixture.expect((182, 62, 129), minimum=32)
    shell.key('left')

    # Exclude the caret and selected line from the scroll oracle.
    with damage_region(fixture.work / 'graphics.sock', page) as (pixels, until_difference, _):
        original = bytes(pixels)
        start_scroll = time.monotonic_ns()
        shell.key('pgdn')
        scrolled = until_difference(original, 1800)
        shell.key('ctrl-home')
        until_difference(original, 180, restore=True)
    shell.key('ctrl-s')
    # The P7 fixture also samples maximum parallelism. Give the fixed 32
    # outputs time to complete, keeping edits and their timings unchanged.
    if fixture.geany.startswith('compile-'):
        time.sleep(2)
    shell.key('ctrl-q')
    fixture.expect((22, 77, 144), minimum=128, timeout=45)
    (fixture.results / 'geany-pixels.json').write_text(json.dumps(
        dict(cold_open_ns=ready - start, edit_ns=edits,
             page_down_ns=scrolled - start_scroll, selected=True, returned_to_start=True), indent=2))


def collect(text, output, load, expected_renderer):
    result = re.search(rf'^P1GEANY {load} (\d+) verified$', text, re.M)
    if not result:
        raise RuntimeError('Geany did not save the expected document')
    rounds = int(result[1])
    completed = re.search(r'^P7GEANY build_completed ([1-9]\d*)$', text, re.M)
    if load.startswith('compile-') and not completed:
        raise RuntimeError('parallel build did not finish all targets')
    if (load == 'compile' and not rounds) or (rounds and not load.startswith('compile')):
        raise RuntimeError('missing parallel compilation progress')
    if load == 'glmark':
        from glmark_report import collect_glmark
        collect_glmark(text, output, expected_renderer)
    groups = {}
    for name, fields in re.findall(r'^P6GEANY (editor|build|pipeline) (id=.*)$', text, re.M):
        groups[name] = dict(item.split('=', 1) for item in fields.split())
    expected = {'editor': ('application', 1)}
    if load.startswith('compile'):
        expected.update(build=('application', 2), pipeline=('job', 2))
    if groups.keys() != expected.keys() or any(
            groups[name]['kind'] != kind or int(groups[name]['members']) < count
            for name, (kind, count) in expected.items()):
        raise RuntimeError(f'unexpected P6 workload membership: {groups}')
    if len({group['id'] for group in groups.values()}) != len(groups):
        raise RuntimeError('desktop benchmark workloads share an identity')
    if len({group['parent'] for group in groups.values()}) != 1:
        raise RuntimeError('desktop workloads do not share the login parent')
    if any(int(group['user_ns']) + int(group['kernel_ns']) == 0 for group in groups.values()):
        raise RuntimeError('desktop workload has no accounted CPU time')
    report = json.loads((output / 'geany-pixels.json').read_text())
    report.update(load=load, verified_file=True, compile_rounds_during_edit=rounds, workloads=groups,
                  edit=summarize(report['edit_ns']))
    if completed:
        report['compile_rounds_including_final_join'] = int(completed[1])
    (output / 'geany.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: Geany {load} replay, {rounds} parallel compile rounds, {report["edit"]}', flush=True)
