# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Public Wayland clients and real keyboard/mouse events for the TVVT launcher."""
import json
import re
import statistics
import time

from desktop_apps_fixture import capture, marker

SCOPE = (132, 73, 184)
ACTIVE = (51, 82, 101)
CANVAS = (19, 22, 34)
FILES = (34, 39, 58)


def wait_log(d, pattern, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        matches = re.findall(pattern, d.serial.read_text(errors='replace'))
        if matches:
            return matches[-1]
        time.sleep(.025)
    raise RuntimeError(f'missing guest signal {pattern}')


def terminal(d, command, timeout=15):
    """Serial commands belong to the VT. Here use a fresh colored terminal marker."""
    d.launcher_mark += 1
    d.keyboard.type_text(command + '; ' + marker(d.launcher_mark) + '\n')
    d.expect((18, 201, d.launcher_mark), minimum=180, timeout=timeout)


def start(d, text='', *, immediate=False, name=None, active=ACTIVE):
    k = d.keyboard
    k.key('meta_l-spc')
    if not immediate:
        d.expect(active, minimum=14000)
    if text:
        k.type_text(text)
    if name:
        time.sleep(.2)
        capture(d, name)


def dismiss(d):
    d.keyboard.key('esc')
    d.expect(ACTIVE, minimum=14000, visible=False)
    time.sleep(.075)


def launch_probe(d, query, *, secondary=False, immediate=False):
    start(d, query, immediate=immediate)
    d.keyboard.key('shift-ret' if secondary else 'ret')
    d.expect(SCOPE)
    d.keyboard.key('alt-f4')
    d.expect(SCOPE, visible=False)


def launcher_benchmark(d):
    """Keep application launches and cold scan time separate from warm queries."""
    pid = wait_log(d, r'WCPANEL first_map_ns=.* pid=(\d+)')
    d.benchmark_cases = []

    def sample():
        terminal(d, f'launcher-probe --rss {pid} >> ~/.apps')

    def measure(group, text, *, launch=False, immediate=False):
        d.benchmark_cases.append((group, text, launch))
        if launch:
            launch_probe(d, text, immediate=immediate)
        else:
            start(d, text, immediate=immediate)
            time.sleep(.15)
            dismiss(d)

    sample()
    measure('cold', '')
    terminal(d, 'launcher-probe --setup >> ~/.apps 2>&1')
    time.sleep(.35)
    for _ in range(6):
        measure('normal', 'appearance')
        measure('normal', 'scope', launch=True)
    sample()
    terminal(d, 'launcher-probe --populate 10000 >> ~/.apps 2>&1', timeout=60)
    wait_log(d, r'LAUNCHER index=apps entries=1\d{4} us=\d+', timeout=60)
    for _ in range(6):
        measure('large', 'specimen 09999')
        measure('large', 'scope', launch=True)
    measure('large', 'specimen 09999', launch=True, immediate=True)
    sample()
    terminal(d, 'cat ~/.launch-actions >> ~/.apps')


def exercise(d):
    d.launcher_mark = 100
    if d.suite == 'launcher-benchmark':
        launcher_benchmark(d)
    else:
        launcher_interactions(d)


def stats(values):
    values = sorted(values)
    if not values:
        raise RuntimeError('missing latency samples')
    return dict(n=len(values), median_us=round(statistics.median(values) / 1000, 1),
                p95_us=round(values[(len(values) * 95 - 1) // 100] / 1000, 1),
                max_us=round(values[-1] / 1000, 1))


def summarize(d, log, report):
    """Match guest CLOCK_MONOTONIC stamps, with no host key-injection timestamps."""
    events = [(int(ticket), action, int(stamp))
              for ticket, action, stamp in re.findall(r'WCLAUNCH (\d+) (.) (\d+)', log)]
    samples = {}
    for serial, length, count, stamp in re.findall(r'WCMODEL (\d+) (\d+) (\d+) (\d+)', log):
        samples.setdefault(int(serial), []).append((int(length), int(count), int(stamp)))
    starts = [i for i, (_, action, _) in enumerate(events) if action == 'O']
    if len(starts) != len(d.benchmark_cases):
        raise RuntimeError(f'incomplete launcher trace: {len(starts)} starts')
    values = {}
    rows = []
    for (group, text, launched), start, stop in zip(d.benchmark_cases, starts, starts[1:] + [len(events)]):
        serial, _, opened = events[start]
        phases = {}
        for ticket, action, stamp in events[start:stop]:
            # A toplevel maps after closing the chooser. All other samples
            # must belong to this opening, even with a retained layer.
            if ticket == serial or action == 'V':
                phases.setdefault(action, []).append(stamp)
        if ('M' not in phases or ('A' if launched else 'X') not in phases or
                ('V' in phases) != launched):
            raise RuntimeError(f'missing launcher events for serial {serial}: {phases}')
        raw = dict(serial=serial, group=group, launch=launched, events=phases,
                   results=samples.get(serial, []))
        rows.append(raw)
        times = values.setdefault(group, {phase: [] for phase in
                                          ('map', 'model', 'buffer', 'accept', 'client', 'application')})
        times['map'].append(phases['M'][0] - opened)
        keys = phases.get('K', [])
        if len(keys) != len(text) + 1:
            raise RuntimeError(f'incomplete keys, serial {serial}: {keys}')
        if not raw['results'] or raw['results'][-1][0] != len(text):
            raise RuntimeError(f'query did not settle: {raw}')
        if launched:
            # Separate selection and the private serial check from GIO,
            # process launch and drawing the application's first frame.
            accepted, view = phases['A'][0], phases['V'][0]
            if not keys[-1] <= accepted <= view:
                raise RuntimeError(f'out-of-order launch for serial {serial}: {phases}')
            times['accept'].append(accepted - keys[-1])
            times['client'].append(view - accepted)
            times['application'].append(view - keys[-1])
        # A coalesced search publishes only the latest query. Use the key
        # completing that prefix. Do not invent a result for skipped versions.
        seen = set()
        for prefix, _, stamp in raw['results']:
            if prefix == 0 or prefix in seen:
                continue
            seen.add(prefix)
            key = keys[prefix - 1]
            if stamp < key:
                raise RuntimeError('model and compositor clocks disagree')
            times['model'].append(stamp - key)
            # First later launcher buffer is a proxy for redraw, not display scanout.
            frame = next((t for t in phases.get('B', []) if t >= stamp), None)
            if frame:
                times['buffer'].append(frame - key)
    data = {group: {phase: stats(durations) for phase, durations in phases.items() if durations}
            for group, phases in values.items()}
    data['panel_idle'] = {k: int(v) for k, v in
                          re.findall(r'(\w+)=(\d+)', re.search(r'WCPANEL (.+)', log)[1])}
    data['panel_rss_bytes'] = [int(x) for x in re.findall(r'LAUNCH RSS pid=\d+ bytes=(\d+)', report)]
    data['index'] = [dict(entries=int(n), us=int(t)) for n, t in
                     re.findall(r'LAUNCHER index=apps entries=(\d+) us=(\d+)', log)]
    if (len(data['panel_rss_bytes']) != 3 or not any(item['entries'] >= 10000 for item in data['index'])
            or report.count('LAUNCH CLIENT --client Scope Test %') != 12 or
            'LAUNCH CLIENT --bench 09999' not in report):
        raise RuntimeError('incomplete launcher workload\n' + report)
    (d.results / 'launcher-samples.json').write_text(json.dumps(rows, indent=2) + '\n')
    (d.results / 'launcher-benchmark.json').write_text(json.dumps(data, indent=2) + '\n')
    print('Launcher latency and panel footprint', data)


def collect(d, report):
    log = d.serial.read_text(errors='replace')
    if ('LAUNCH FAIL' in report or 'Launcher did not map on time' in log or
            'LAUNCH PASS matching' not in report or 'LAUNCH PASS desktop metadata' not in report):
        raise RuntimeError('launcher failure\n' + report)
    if d.suite == 'launcher-benchmark':
        summarize(d, log, report)
    else:
        verify_interactions(d, report, log)


def launcher_interactions(d):
    """Exercise authority, focus and activation without an IPC test backdoor."""
    k = d.keyboard
    width, height, _ = d.frame()
    d.move_to(24, 20)
    d.button('left')
    d.expect(ACTIVE, minimum=14000)
    capture(d, 'launcher-panel')
    # A click outside the launcher closes it without activating a window below.
    d.move_to(45, height // 2)
    d.button('left')
    d.expect(ACTIVE, minimum=14000, visible=False)
    if d.extended:
        d.move_to(width + 24, 20)
        d.button('left')
        d.expect(ACTIVE, minimum=14000, secondary=True)
        if d.frame()[2].count(bytes(ACTIVE)) > 14000:
            raise RuntimeError('launcher opened on both outputs')
        k.key('esc')
        d.expect(ACTIVE, minimum=14000, secondary=True, visible=False)
        d.move_to(60, 350)
        d.button('left')

    terminal(d, 'launcher-probe --setup > ~/.apps 2>&1')
    time.sleep(.25)
    launch_probe(d, 'fish', immediate=True)
    launch_probe(d, 'scope', secondary=True)
    # A window remains addressable by a live toplevel handle after focus
    # moves elsewhere. Verify the result by closing only the selected client.
    start(d, 'scope\n')
    d.expect(SCOPE)
    start(d, 'files', name='launcher-files')
    k.key('ret')
    d.expect(FILES)
    start(d, '@scope', name='launcher-windows')
    k.key('ret')
    d.expect(SCOPE)
    k.key('alt-f4')
    d.expect(SCOPE, visible=False)
    d.expect(FILES)
    k.key('alt-f4')
    d.expect(FILES, visible=False)

    # Launch by keyboard, then recover the selection in another client.
    start(d, '=1920/16', name='launcher-calculate')
    k.key('ret')
    d.expect(ACTIVE, minimum=14000, visible=False)
    k.type_text('echo clipboard-')
    k.key('ctrl-shift-v')
    k.type_text(' >> ~/.apps\n')
    start(d, '>echo without-terminal >> ~/.apps')
    k.key('shift-ret')
    d.expect(ACTIVE, minimum=14000, visible=False)
    start(d, '>echo with-terminal >> ~/.apps; sleep 1\n')
    time.sleep(.48)
    capture(d, 'launcher-command')
    time.sleep(1.1)
    start(d, 'theme\n')
    d.expect(CANVAS, rows=(100, height), minimum=210000)
    capture(d, 'launcher-theme')
    k.key('alt-f4')
    d.expect(CANVAS, rows=(100, height), minimum=210000, visible=False)
    start(d, 'logout\n')
    time.sleep(.25)
    capture(d, 'launcher-confirm')
    k.key('ret')  # a repeated ordinary Enter cannot confirm
    k.key('esc')
    d.expect(ACTIVE, minimum=14000)
    dismiss(d)
    start(d, 'reboot\n')
    d.expect(ACTIVE, minimum=14000)
    time.sleep(.2)
    capture(d, 'launcher-refuse')
    dismiss(d)

    terminal(d, 'mkdir -p "Example Folder"; echo content > "Example Folder/two words.txt"')
    start(d, '~/Example')
    k.key('tab')
    time.sleep(.2)
    k.type_text('two')
    time.sleep(.2)
    capture(d, 'launcher-directory')
    k.key('shift-ret')
    d.expect(FILES)
    time.sleep(.5)
    capture(d, 'launcher-reveal')
    k.key('alt-ret')
    d.expect((51, 56, 74), minimum=85000)
    # Initial properties paint can precede focus delivery and Qt's dialog loop.
    # Verify the settled dialog, then send one Escape to that window.
    time.sleep(.2)
    d.expect((51, 56, 74), minimum=85000)
    capture(d, 'launcher-properties')
    k.key('esc')
    # Wait for the modal to retire before closing the parent. During the
    # transition an empty frame alone does not prove either view has gone.
    d.expect((51, 56, 74), minimum=85000, visible=False)
    d.expect(FILES)
    k.key('ctrl-w')
    d.expect(FILES, visible=False)
    start(d, '~/Example Folder/two\n')
    d.expect((255, 255, 255), minimum=250000)
    time.sleep(.25)
    capture(d, 'launcher-editor')
    k.key('alt-f4')
    d.expect((255, 255, 255), minimum=250000, visible=False)
    time.sleep(.25)
    # Make the source workspace nonempty so its number stays stable
    # through dynamic creation and compaction on both outputs.
    start(d, 'scope\n')
    d.expect(SCOPE)
    start(d, 'workspace 2\n')
    d.expect(SCOPE, visible=False)
    time.sleep(.15)
    capture(d, 'launcher-workspace')
    k.key('meta_l-1')
    d.expect(SCOPE)
    k.key('alt-f4')
    d.expect(SCOPE, visible=False)

    # Menu input and output stay in the calling process group. Only the
    # explicit command prefix is allowed to create a shell.
    for query, option in [('be', ''), ('be', '--index')]:
        k.type_text("printf 'Alpha\\nBeta\\nDelta\\n' | tvvt-menu -i " + option +
                    " -p Choose >> ~/.apps\n")
        d.expect(FILES)
        k.type_text(query + '\n')
        d.expect(FILES, visible=False)

    # A wheel gesture must expose more than the first screenful. Activate
    # the row under the pointer, even when it isn't the keyboard selection.
    terminal(d, 'launcher-probe --populate 64 >> ~/.apps')
    wait_log(d, r'LAUNCHER index=apps entries=\d{2} us=\d+')
    start(d, 'specimen')
    time.sleep(.2)
    d.move_to(width // 2, height // 2)
    for _ in range(6):
        d.button('wheel-down')
    time.sleep(.4)
    capture(d, 'launcher-scroll')
    d.button('left')
    d.expect(SCOPE)
    k.key('alt-f4')
    d.expect(SCOPE, visible=False)
    d.move_to(30, height // 2)

    start(d)
    k.key('ctrl-comma')
    d.expect(ACTIVE, minimum=14000, visible=False)
    d.expect(CANVAS, rows=(100, height), minimum=210000)
    capture(d, 'launcher-appearance')
    k.key('alt-c')
    time.sleep(.18)
    k.key('alt-a')
    time.sleep(.35)
    k.key('alt-f4')
    d.expect(CANVAS, rows=(100, height), minimum=210000, visible=False)
    terminal(d, 'cat ~/.config/tvvt-shell/launcher.ini >> ~/.apps')
    start(d, '>echo disabled >> ~/.apps\n')
    time.sleep(.22)
    capture(d, 'launcher-disabled')
    k.key('esc')
    time.sleep(.15)
    terminal(d, 'rm ~/.config/tvvt-shell/launcher.ini')
    start(d, 'scope')
    k.key('ctrl-p')
    time.sleep(.22)
    dismiss(d)
    terminal(d, 'cat ~/.local/state/tvvt-shell/launcher.json >> ~/.apps; echo >> ~/.apps')

    # Kill the supervised panel during an active opening, not after exit.
    pid = wait_log(d, r'Desktop panel launched pid=(\d+)')
    starts = d.serial.read_bytes().count(b'Desktop panel launched pid=')
    k.type_text(f'(sleep 2; kill -9 {pid}) &\n')
    start(d, '>echo unexpected >> ~/.apps')
    d.expect(ACTIVE, minimum=14000, visible=False, timeout=8)
    deadline = time.monotonic() + 8
    # The kernel can immediately recycle a PID after the old connection retires.
    while d.serial.read_bytes().count(b'Desktop panel launched pid=') == starts:
        if time.monotonic() >= deadline:
            raise RuntimeError('launcher supervisor did not replace the panel')
        time.sleep(.05)
    d.expect(CANVAS, panel=True)
    time.sleep(.3)
    launch_probe(d, 'scope')
    earlier = d.serial.read_bytes().count(b'All native outputs ready')
    start(d, '>echo unexpected >> ~/.apps')
    k.key('meta_l-l')
    d.expect_protected()
    k.type_text('denied\n')
    d.expect_protected(denied=True)
    k.type_text(d.password + '\n')
    d.await_resume(earlier)
    d.expect(CANVAS, panel=True)
    d.expect(ACTIVE, minimum=14000, visible=False)
    time.sleep(.22)
    terminal(d, 'cat ~/.launch-actions >> ~/.apps; echo launcher-done >> ~/.apps')


def verify_interactions(d, report, log):
    if d.password in log or any(row in report.splitlines() for row in ('unexpected', 'disabled')):
        raise RuntimeError('launcher input escaped its opening')
    for marker in ('LAUNCH PASS child descriptor isolation', 'LAUNCH CLIENT --client Scope Test %', 'LAUNCH CLIENT --new', 'launcher-done',
                   'commands=false', 'without-terminal', 'with-terminal', 'clipboard-120', 'Beta', '\n1\n',
                   '"scope.desktop"'):
        if marker not in report:
            raise RuntimeError(f'missing {marker} in launcher report\n{report}')
    clicked = re.search(r'LAUNCH CLIENT --bench (\d+)', report)
    if not clicked or int(clicked[1]) < 7:
        raise RuntimeError('wheel did not scroll past the first page\n' + report)
    store = json.loads(next(line for line in report.splitlines() if line.startswith('{"pins"')))
    if ('scope.desktop' not in store['pins'] or 'scope.desktop' not in store['recent']
            or any(not name.endswith('.desktop') for name in store['recent'])):
        raise RuntimeError(f'invalid launcher state {store}')
    if d.extended and len(set(re.findall(r'Launcher mapped .*?output=([-\w]+)', log))) < 2:
        raise RuntimeError('no independent secondary launcher')
    print('PASS: launcher providers, activation, CLI, private seat, outputs, restart and lock')
