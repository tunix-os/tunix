# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise a live keyboard-controlled Freedoom map and the shipped DEMO1."""
import json
import re
import time

from iommu_test import qmp_commands
from wayland_latency import damage_region
from wayland_latency_summary import summarize


def replay(fixture):
    shell = fixture.keyboard
    count = fixture.workers if fixture.doom == 'cpu' else 0
    engine = ('SDL_VIDEODRIVER=wayland SDL_RENDER_DRIVER=opengles2 '
              f'wayland-latency load {count} chocolate-doom '
              '-iwad /usr/share/games/doom/freedoom1.wad -fullscreen '
              '-nogui -nosound -nomusic -nograbmouse -nojoy '
              '-extraconfig "$HOME/.doom-benchmark.cfg"')
    marker = (22, 77, 144)
    paint = 'printf "\\033[48;2;22;77;144m            \\033[0m\\n"'
    report = '>> "$LATENCY_REPORT" 2>&1'
    shell.type_text('printf "show_endoom 0\\n" > "$HOME/.doom-benchmark.cfg"; '
                    + engine + ' -timedemo demo1 ' + report + '; '
                    'echo "P3EXIT demo $?" ' + report + '; ' + paint + '\n')
    fixture.expect(marker, minimum=128, timeout=90)
    shell.type_text("printf '\\033[2J\\033[H'\n")
    fixture.expect(marker, visible=False, minimum=128)
    shell.type_text(engine + ' -warp 1 1 -skill 1 -nomonsters -tunix-input-trace '
                    + report + '; echo "P3EXIT live $?" ' + report + '; ' + paint + '\n')

    # Observe the level, above the weapon and the animated status bar.
    until = time.monotonic() + 30
    while time.monotonic() < until:
        width, height, pixels = fixture.frame()
        box = (width // 2 - 80, height // 2 - 160, 160, 80)
        stride = width * 3
        tile = b''.join(pixels[y * stride + box[0] * 3:y * stride + (box[0] + box[2]) * 3]
                        for y in range(box[1], box[1] + box[3]))
        if len({tile[i:i+3] for i in range(0, len(tile), 3)}) > 64:
            break
    else:
        fixture.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError('Freedoom level did not paint')
    # The EGL renderer recreates SDL's initial toplevel. Focus the resulting
    # game window explicitly before measuring the first turn.
    time.sleep(.5)
    first_stats = fixture.measure(repin=True)
    timestamps = []
    with damage_region(fixture.work / 'graphics.sock', box) as (pixels, changed, refresh):
        for i in range(fixture.interactive_samples):
            refresh()
            before = bytes(pixels)
            direction = 'left' if i % 2 == 0 else 'right'
            def key(down):
                qmp_commands(fixture.qmp, [('input-send-event', {'events': [
                    {'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': direction}}}
                ]})])
            start = time.monotonic_ns()
            key(True)
            try:
                timestamps.append(changed(before, 1000) - start)
                time.sleep(.1)
            except (RuntimeError, OSError) as error:
                raise RuntimeError(f'Freedoom turn {i + 1} did not repaint') from error
            finally:
                key(False)
            time.sleep(.2)
    def menu_key(key):
        qmp_commands(fixture.qmp, [('send-key', {'hold-time': 100,
                                               'keys': [{'type': 'qcode', 'data': key}]})])

    menu_key('f10')
    time.sleep(.25)
    menu_key('y')
    fixture.expect(marker, minimum=128)
    last_stats = fixture.measure()
    (fixture.results / 'doom-pixels.json').write_text(json.dumps(timestamps))
    (fixture.results / 'doom-scheduling.json').write_text(json.dumps(
        dict(start=first_stats, end=last_stats, counters={
            name: last_stats['counts'][name] - initial
            for name, initial in first_stats['counts'].items()
        }), indent=2) + '\n')


def collect(text, fixture):
    done = re.search(r'timed (\d+) gametics in (\d+) realtics \(([0-9.]+) fps\)', text)
    turns = [list(map(int, row)) for row in re.findall(r'^P3DOOMTURN (\d+) (\d+) (-?\d+)$', text, re.M)]
    workers = [list(map(int, row)) for row in re.findall(r'^P3WORK (\d+) (\d+) (\d+) (\d+)$', text, re.M)]
    if (not done or int(done[1]) != 7117 or int(done[2]) <= 0 or
            'P3EXIT demo 255' not in text.splitlines() or 'P3EXIT live 0' not in text.splitlines() or
            len(turns) != fixture.interactive_samples or
            any(b < a or angle * (-1 if i % 2 else 1) <= 0 for i, (a, b, angle) in enumerate(turns)) or
            len(workers) != (2 * fixture.workers if fixture.doom == 'cpu' else 0) or
            any(not cpu or not units for _, _, cpu, units in workers)):
        raise RuntimeError('incomplete Doom simulation, timedemo or background work')
    pixels = json.loads((fixture.results / 'doom-pixels.json').read_text())
    report = dict(load=fixture.doom, tuning=fixture.tuning, gametics=int(done[1]),
                  realtics=int(done[2]), fps=float(done[3]), turns=turns, workers=workers,
                  callback_to_command=summarize([b - a for a, b, _ in turns]),
                  host_input_to_changed_pixels=summarize(pixels))
    (fixture.results / 'doom.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: Freedoom {fixture.doom}, {done[3]} timedemo fps, '
          f'{len(turns)} verified turns', flush=True)
