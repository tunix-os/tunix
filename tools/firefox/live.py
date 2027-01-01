# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
"""Opt-in live site smoke test. Each invocation uses disposable, signed-out profiles."""
import os
import time

from desktop_apps_fixture import capture, marker
from httpget_fixture import guest_command

SITES = ('www.youtube.com', 'office.com')


def exercise(d):
    d.early_exits = []
    launch = 'firefox'
    if os.getenv('FIREFOX_LIVE_NO_JIT') == '1':
        launch = 'firefox-checkpoint --no-jit /usr/lib/firefox-esr/firefox'
    for i, host in enumerate(SITES, 1):
        done = 134 + i
        d.keyboard.type_text(
            f'mkdir pf{i}; TUNIX_FIREFOX_TRACE=1 {launch} -no-remote -profile "$PWD/pf{i}" '
            f'https://{host}/ >> ~/.apps 2>&1; echo {host}:$? >> ~/.apps; ' +
            marker(done) + '\n')
        start = time.monotonic()
        next_sample = 5
        while time.monotonic() - start < 35:
            _, _, pixels = d.frame()
            if pixels.count(bytes((18, 201, done))) > 256:
                # Still collect the session log. A clean exit before Ctrl-W
                # can also mean that the launcher failed to start a window.
                d.early_exits.append(host)
                break
            if time.monotonic() - start > next_sample:
                capture(d, f'{host}-{next_sample}')
                next_sample += 10
            time.sleep(.6)
        else:
            capture(d, host)
            d.keyboard.key('ctrl-w')
            d.expect((18, 201, done), minimum=256, timeout=30)
        capture(d, host + '-exit')


def collect(d):
    report = guest_command(d.qmp, d.serial, 'cat ~/.apps', timeout=50)
    (d.results / 'firefox-live.log').write_text(report)
    if d.early_exits:
        raise RuntimeError(f'Firefox exited early on {d.early_exits}, see firefox-live.log')
    if 'Exiting due to channel error' in report or 'Operation not supported' in report:
        raise RuntimeError('content worker IPC failure, see firefox-live.log')
    for host in SITES:
        if f'{host}:0' not in report:
            raise RuntimeError(f'{host} exited abnormally, see firefox-live.log')
    print('PASS: both live Firefox sessions exited normally. Inspect site captures for content.')
