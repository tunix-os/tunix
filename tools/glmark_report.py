# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check that the background Wayland GLES2 workload made real progress."""

import json
import re


def collect_glmark(text, output, expected_renderer):
    renderer = re.search(r'^\s*GL_RENDERER:\s*(.+)$', text, re.M)
    bounds = re.search(r'^GLMARK_WINDOW (\d+) (\d+)$', text, re.M)
    scenes = re.findall(r'^\[build\].*?FPS: (\d+) FrameTime: ([\d.]+) ms Frames: (\d+)', text, re.M)
    if not renderer or not bounds:
        raise RuntimeError('glmark2 did not report a renderer and workload interval')
    if expected_renderer and expected_renderer.casefold() not in renderer[1].casefold():
        raise RuntimeError(f'expected {expected_renderer} workload, got {renderer[1]}')
    before, after = map(int, bounds.groups())
    frames = sum(int(row[2]) for row in scenes[before:after])
    if not 0 < before < after <= len(scenes) or not frames:
        raise RuntimeError('glmark2 did not complete any measured scenes while the client was active')
    report = dict(renderer=renderer[1], frames_during_client=frames, scenes=[
        dict(fps=int(fps), frame_ms=float(ms), frames=int(count)) for fps, ms, count in scenes[before:after]])
    (output / 'glmark.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: glmark2 {renderer[1]}, {frames} frames during foreground activity', flush=True)
