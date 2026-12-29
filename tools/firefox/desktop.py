# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Exercise real browser input and paint in an ordinary TVVT session."""

import json
import os
import re
import statistics
import time
from urllib.parse import unquote
from desktop_apps_fixture import capture, marker


def wait_for_document(desktop):
    """Check the final paint and catch early exits during long WebGL suites."""
    webgl = os.getenv('FIREFOX_WEBGL_SOURCE')
    progress = 0
    idle_timeout = 1500 if webgl else 115
    deadline = time.monotonic() + idle_timeout
    while time.monotonic() < deadline:
        _, _, pixels = desktop.frame()
        if pixels.count(bytes((38, 132, 70))) > 16000:
            return
        # The shell writes marker(135) immediately after Firefox exits.
        # Collect the browser log now instead of waiting for the CTS timeout.
        if pixels.count(bytes((18, 201, 135))) > 256:
            raise RuntimeError('Firefox exited before painting the final document')
        if webgl:
            # webgl.html paints a growing bar above the test iframe. Count
            # its pixels instead of assuming a fixed window size or origin.
            painted = pixels.count(bytes((34, 205, 221)))
            if painted > progress:
                progress = painted
                deadline = time.monotonic() + idle_timeout
        # Repeated high-rate QMP captures contend with the GPU under test.
        time.sleep(0.5)
    raise RuntimeError('Firefox did not paint the final document')


def audio(d):
    # A real pointer click supplies transient activation without weakening
    # autoplay policy. The result is verified outside the VM after shutdown.
    d.keyboard.type_text(
        'mkdir profile; TUNIX_FIREFOX_TRACE=1 firefox -no-remote -profile "$PWD/profile" '
        'file:///usr/share/firefox-test/audio.html > ~/.apps 2>&1; echo browser:$? >> ~/.apps; '
        'audioctl stats >> ~/.apps; ' + marker(135) + '\n')
    try:
        d.expect((37, 66, 119), timeout=75, minimum=16000)
        width, height, _ = d.frame()
        d.move_to(width // 2, height // 2)
        d.button('left')
        d.expect((38, 132, 70), timeout=12, minimum=16000)
        capture(d, 'audio')
    except RuntimeError:
        capture(d, 'audio-failure')
    d.keyboard.key('ctrl-w')
    d.expect((18, 201, 135), timeout=18, minimum=256)


def exercise(desktop):
    # A browser that exits during a suite must not leave the last successful
    # run's measurements beside this run's screenshots and VM log.
    for name in ('firefox.log', 'animation.json'):
        (desktop.results / name).unlink(missing_ok=True)
    expected = desktop.expected_renderer or ''
    if not re.fullmatch(r'[A-Za-z0-9_-]*', expected):
        raise ValueError('expected one renderer token')
    desktop.keyboard.type_text(
        f'sh /usr/share/firefox-test/desktop.sh {expected} >~/.apps 2>&1; '
        'echo browser:$? >>~/.apps; ' + marker(135) + '\n')
    try:
        desktop.expect((37, 66, 119), timeout=75, minimum=16000)
        desktop.expect((96, 194, 128), timeout=30, minimum=6000)
        width, height, pixels = desktop.frame()
        if desktop.renderer == 'pixman' and pixels.count(bytes.fromhex('594e61')) > 1024:
            print('Firefox web content: no WebGL context offered', flush=True)
        else:
            desktop.expect((255, 204, 51), minimum=3200)
            desktop.expect((204, 102, 255), minimum=3200)
            print('Firefox WebGL 1 + 2, instancing, readback and context restoration passed',
                  flush=True)
        capture(desktop, 'firefox')
        desktop.move_to(width // 2, height // 2)
        desktop.button('left')
        desktop.expect((118, 55, 119), minimum=16000)
        desktop.keyboard.key('t')
        desktop.expect((18, 137, 110), minimum=16000)
        desktop.keyboard.key('g')
        wait_for_document(desktop)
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


def animation_samples(report, key, label):
    """Read raw intervals from the browser download, excluding the warmup."""
    record = re.search(rf'^Firefox {key}=(\d+(?:,\d+)*)$', report, re.MULTILINE)
    values = list(map(int, record[1].split(','))) if record else []
    if len(values) != 240 or not sum(values):
        raise RuntimeError(f'missing or malformed Firefox {label} animation samples')
    result = dict(intervals_us=values, median_us=statistics.median(values),
                  p95_us=sorted(values)[(95 * len(values) - 1) // 100])
    print(f'Firefox {label} callback intervals: median {result["median_us"] / 1000:.2f} ms, '
          f'p95 {result["p95_us"] / 1000:.2f} ms')
    return result


def webgl_counts(report):
    """Require complete, ordered profiles. A missing result is not a zero."""
    rows = re.findall(r'^Firefox WebGL CTS ([12])/(\d+)/(\d+)/(\d+)/(\d+)$', report, re.M)
    errors = re.findall(r'^Firefox WebGL CTS ([12])/error/(.*)$', report, re.M)
    for version, page in errors:
        print(f'WebGL {version} error: {unquote(page)}')
    if [r[0] for r in rows] != ['1', '2']:
        raise RuntimeError('missing or duplicate WebGL conformance summaries, see firefox.log')
    counts = {}
    for version, pages, passed, skipped, failed in rows:
        print(f'WebGL {version}: {pages} pages run, {passed} passed, '
              f'{skipped} skipped, {failed} failed')
        counts[version] = dict(pages=int(pages), passed=int(passed),
                               skipped=int(skipped), failed=int(failed))
    if errors or any(not c['pages'] or not c['passed'] or c['failed'] for c in counts.values()):
        raise RuntimeError('WebGL conformance failure, see firefox.log')
    return counts


def collect(desktop, report):
    # A guest can have a working EGL panel and a software browser, or vice
    # versa. Check the first real swap in Gecko, independently of the panel.
    # Firefox can create an auxiliary software renderer after a GPU swap.
    # Only the EGL compositor's own swap proves GPU WebRender.
    counts = webgl_counts(report) if os.getenv('FIREFOX_WEBGL_SOURCE') else None
    swaps = re.findall(r'^Firefox WebRender EGL swap renderer=(.+)$', report, re.M)
    accelerated = bool(swaps)
    lines = report.splitlines()
    checks = {
        'final document': getattr(desktop, 'firefox_painted', False),
        'browser exit': 'browser:0' in lines,
        'download': 'Firefox XDG download passed' in report,
        'TLS navigation': 'Firefox peer TLSv1.3 proof.html' in report,
        'content filtering': report.count('Firefox peer TLSv1.3 allowed.js') >= 2,
        'WebRender backend': accelerated == (desktop.renderer == 'egl'),
    }
    if desktop.renderer == 'pixman':
        checks['software presentation'] = ('Firefox WebRender software' in report and
                                           ' EGL swap renderer=' not in report)
    if accelerated:
        if desktop.expected_renderer:
            checks['WebRender GPU'] = all(desktop.expected_renderer.casefold() in name.casefold()
                                           for name in swaps)
        checks['WebGL renderer identities'] = 'Firefox matching_profiles=2' in lines
    failures = [name for name, ok in checks.items() if not ok]
    # Animation samples often occupy the entire tail of the log. Surface the
    # first failed driver request even if the browser recovered and exited.
    error = next((line for line in lines if re.search(r'tunix [^:]+: operation', line)), None)
    if error:
        failures.append(error)
    if failures:
        raise RuntimeError('Firefox desktop: ' + ', '.join(failures) + ' (see firefox.log)')
    # Keep the original DOM fields stable and measure the GPU workload
    # separately. The output's refresh rate is not a pass/fail threshold.
    result = dict(renderer=desktop.renderer, swaps=swaps, **animation_samples(report, 'intervals_us', 'DOM'))
    if counts:
        result['conformance'] = counts
    if accelerated or 'Firefox webgl2_us=' in report:
        result['webgl2'] = animation_samples(report, 'webgl2_us', 'WebGL 2')
    (desktop.results / 'animation.json').write_text(json.dumps(result, indent=2) + '\n')
    print('PASS: Firefox ESR GTK Wayland,', f'EGL ({swaps[0]})' if accelerated else 'software',
          'presentation, canvas, mouse, tabs, TLS, worker Wasm, IndexedDB, uBlock Origin, '
          'process snapshot, clipboard and exit')
