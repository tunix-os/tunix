# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Join game input, simulation and observation without mixing clock domains."""
import json
import re

from wayland_key_latency import ORIGIN, WARMUP, latency_stats


def collect(text, output, hz, count, delay):
    settings = re.search(r'^P0GAME (\d+) (\d+) (\d+) (\d+)$', text, re.M)
    redraw = re.search(r'^P0REDRAW (\d+) (\d+)$', text, re.M)
    if not settings or not redraw or int(redraw[1]) < 2 or not int(redraw[2]):
        raise ValueError('missing game or second-window progress')
    rate, refresh, epoch, missed = map(int, settings.groups())
    if rate != hz or not refresh:
        raise ValueError('unexpected simulation rate or output mode')
    game = [tuple(map(int, row.split())) for row in re.findall(r'^P0INPUT (.*)$', text, re.M)]
    forwards = [tuple(map(int, row.split())) for row in re.findall(r'^W9KEY (.*)$', text, re.M)]
    irq_trace = json.loads((output / 'game-irq.json').read_text())
    if irq_trace['origin'] != ORIGIN:
        raise ValueError('unexpected game IRQ timing origin')
    edges = irq_trace['edges']
    observed = [json.loads(row) for row in (output / 'game.jsonl').read_text().splitlines()]
    total = WARMUP + count
    if ([row[0] for row in game] != list(range(1, total + 1))
            or len(edges) != 2 * total or [r['sequence'] for r in observed[1:]] != list(range(1, count + 1))
            or len(forwards) not in (total, total + 1)):
        raise ValueError('incomplete game timing sequence')

    rows = []
    for (i, callback, consumed, tick), (j, code, forward, received, _, start, end, *frame), irq in zip(
            game, forwards[:total], edges[::2], strict=True):
        if j != i or code != 30 or not irq <= received <= forward <= callback <= consumed:
            raise ValueError(f'inconsistent game timestamps at press {i}')
        if hz and (tick < 1 or consumed < epoch + tick * 10**9 // hz):
            raise ValueError(f'input consumed before simulation tick {tick}')
        if i > WARMUP:
            row = dict(ordinal=i, irq_ns=irq, callback_ns=callback, consumed_ns=consumed,
                             tick=tick, irq_to_callback_ns=callback - irq,
                             callback_to_tick_ns=consumed - callback, irq_to_seat_ns=received - irq,
                             irq_wait_in_frame_ns=max(0, min(received, end) - max(irq, start)),
                             host_input_to_pixel_ns=observed[i - WARMUP]['rfb_ns'])
            if frame:
                cpu, present, exported, retired = frame
                row.update(frame_wall_ns=end - start, frame_cpu_ns=cpu)
                if start <= present <= exported <= retired <= end:
                    row.update(irq_wait_in_export_ns=max(0, min(received, exported) - max(irq, present)),
                               irq_wait_in_present_ns=max(0, min(received, retired) - max(irq, exported)))
            rows.append(row)
    metrics = {key: latency_stats([row[key] for row in rows]) for key in (
        'irq_to_callback_ns', 'callback_to_tick_ns', 'irq_to_seat_ns',
        'irq_wait_in_frame_ns', 'host_input_to_pixel_ns')}
    result = dict(simulation_hz=hz, output_hz=refresh, delayed=delay, missed_ticks=missed,
                  redraw_swaps=int(redraw[1]), redraw_swaps_per_second=int(redraw[1]) * 1e9 / int(redraw[2]),
                  metrics=metrics, samples=rows)
    (output / 'game-timing.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f'P0 game {hz} Hz, delay={delay}: {metrics}', flush=True)
