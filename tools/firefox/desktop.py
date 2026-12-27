# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Exercise real browser input and paint in an ordinary TVVT session."""

import json
import re
import statistics
import time
from desktop_apps_fixture import capture, marker


def exercise(desktop):
    desktop.keyboard.type_text(
        'sh /usr/share/firefox-test/desktop.sh >~/.apps 2>&1; '
        'echo browser:$? >>~/.apps; ' + marker(135) + '\n')
    try:
        desktop.expect((37, 66, 119), timeout=75, minimum=16000)
        desktop.expect((96, 194, 128), minimum=6000)
        width, height, pixels = desktop.frame()
        if desktop.renderer == 'pixman' and pixels.count(bytes.fromhex('594e61')) > 1024:
            print('Firefox web content: no WebGL context offered', flush=True)
        else:
            desktop.expect((255, 204, 51), minimum=3200)
            print('Firefox web content: WebGL shaders, draw and readback passed', flush=True)
        capture(desktop, 'firefox')
        desktop.move_to(width // 2, height // 2)
        desktop.button('left')
        desktop.expect((118, 55, 119), minimum=16000)
        desktop.keyboard.key('t')
        desktop.expect((18, 137, 110), minimum=16000)
        desktop.keyboard.key('g')
        desktop.expect((38, 132, 70), timeout=115, minimum=16000)
        capture(desktop, 'filter')
        # A real second tab must take keyboard focus, retain the original
        # document and restore it on close. Never send the search query.
        desktop.keyboard.key('ctrl-t')
        desktop.expect((38, 132, 70), minimum=16000, visible=False)
        desktop.keyboard.type_text('tunix browser')
        time.sleep(0.5)
        capture(desktop, 'search')
        # The support page is populated asynchronously. A missing process
        # provider used to leave it blank. Verify the actual page text via
        # a normal user copy/paste within this disposable test profile.
        desktop.keyboard.key('ctrl-l')
        desktop.keyboard.type_text('about:processes\n')
        time.sleep(2)
        capture(desktop, 'processes')
        desktop.keyboard.key('ctrl-l')
        desktop.keyboard.type_text('about:support\n')
        time.sleep(2)
        capture(desktop, 'support')
        desktop.keyboard.key('ctrl-a')
        desktop.keyboard.key('ctrl-c')
        time.sleep(0.3)
        desktop.keyboard.key('ctrl-w')
        desktop.expect((38, 132, 70), minimum=16000)
        desktop.keyboard.key('ctrl-v')
        desktop.expect((99, 60, 134), minimum=16000)
        desktop.keyboard.key('d')
        desktop.expect((54, 73, 153), minimum=16000)
        # Downloads are asynchronous. Allow the popup to appear before
        # dismissing it. The guest checks the actual file after browser exit.
        time.sleep(2)
        desktop.keyboard.key('esc')
        desktop.keyboard.key('ctrl-w')
        desktop.expect((54, 73, 153), minimum=16000, visible=False)
        desktop.expect((18, 201, 135), timeout=18, minimum=256)
        desktop.firefox_painted = True
    except RuntimeError as error:
        print('Firefox screenshot failed:', error, flush=True)
        capture(desktop, 'firefox-failure')
        time.sleep(1)


def collect(desktop, report):
    # A guest can have a working EGL panel and a software browser, or vice
    # versa. Check the first real swap in Gecko, independently of the panel.
    accelerated = 'Firefox WebRender SWGL EGL swap renderer=virgl' in report
    if (not getattr(desktop, 'firefox_painted', False) or 'browser:0' not in report.splitlines()
            or 'Firefox WebRender software' not in report
            or 'Firefox XDG download passed' not in report
            or accelerated != (desktop.renderer == 'egl')
            or (desktop.renderer == 'pixman' and ' EGL swap renderer=' in report)
            or 'Firefox peer TLSv1.3 proof.html' not in report
            or report.count('Firefox peer TLSv1.3 allowed.js') < 2):
        raise RuntimeError('Firefox desktop: ' + report[-2000:])
    # Read the samples from the guest's actual XDG download. Do not turn a
    # particular virtual output's refresh rate into a pass/fail threshold.
    record = re.search(r'^Firefox intervals_us=(\d+(?:,\d+)*)$', report, re.MULTILINE)
    values = list(map(int, record[1].split(','))) if record else []
    if len(values) != 240 or not sum(values):
        raise RuntimeError('missing or malformed Firefox animation samples')
    result = dict(renderer=desktop.renderer, intervals_us=values,
                  median_us=statistics.median(values),
                  p95_us=sorted(values)[(95 * len(values) - 1) // 100])
    (desktop.results / 'animation.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f'Firefox animation callback intervals: median {result["median_us"] / 1000:.2f} ms, '
          f'p95 {result["p95_us"] / 1000:.2f} ms')
    print('PASS: Firefox ESR GTK Wayland,', 'VirGL/EGL' if accelerated else 'software',
          'presentation, canvas, mouse, tabs, TLS, worker Wasm, IndexedDB, uBlock Origin, '
          'process snapshot, clipboard and exit')
