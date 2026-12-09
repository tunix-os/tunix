"""Check Geany's project replay through guest content and RFB pixels."""
from contextlib import contextmanager
import json
import re
import socket
import time

from wayland_latency import Rfb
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


@contextmanager
def region(fixture, box):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(fixture.work / 'graphics.sock'))
        rfb = Rfb(connection)
        pixels = bytearray(box[2] * box[3] * 4)
        rfb.update(box, pixels, incremental=False)

        def until_difference(reference, minimum, *, restore=False):
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                rfb.update(box, pixels, incremental=True)
                distance = sum(a != b for a, b in zip(reference, pixels, strict=True))
                if (distance < minimum if restore else distance >= minimum):
                    return time.monotonic_ns()
            raise RuntimeError('Geany viewport did not respond')

        try:
            yield pixels, until_difference
        finally:
            rfb.close()


def replay(fixture):
    shell = fixture.keyboard
    fixture.keyboard.type_text(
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
    _, x, y, _ = frame
    line = (x // 3, y + 2, 460, 36)
    page = (x // 3, y + 48, 840, 150)
    shell.key('ctrl-home')
    shell.key('end')

    edits = []
    with region(fixture, line) as (pixels, until_difference):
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
    with region(fixture, page) as (pixels, until_difference):
        original = bytes(pixels)
        start_scroll = time.monotonic_ns()
        shell.key('pgdn')
        scrolled = until_difference(original, 1800)
        shell.key('ctrl-home')
        until_difference(original, 180, restore=True)
    shell.key('ctrl-s')
    shell.key('ctrl-q')
    fixture.expect((22, 77, 144), minimum=128, timeout=25)
    (fixture.results / 'geany-pixels.json').write_text(json.dumps(
        dict(cold_open_ns=ready - start, edit_ns=edits,
             page_down_ns=scrolled - start_scroll, selected=True, returned_to_start=True), indent=2))


def collect(text, output, load):
    result = re.search(rf'^P1GEANY {load} (\d+) verified$', text, re.M)
    if not result:
        raise RuntimeError('Geany did not save the expected document')
    rounds = int(result[1])
    if (load == 'compile') != (rounds > 0):
        raise RuntimeError('missing parallel compilation progress')
    report = json.loads((output / 'geany-pixels.json').read_text())
    report.update(load=load, verified_file=True, compile_rounds_during_edit=rounds,
                  edit=summarize(report['edit_ns']))
    (output / 'geany.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: Geany {load} replay, {rounds} parallel compile rounds, {report["edit"]}', flush=True)
