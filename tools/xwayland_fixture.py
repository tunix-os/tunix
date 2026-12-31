# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise X11 presentation and recovery from a native TVVT login."""
import json
import re
import socket
import time

from desktop_apps_fixture import capture, marker


# Match tests/xwayland-render/bench.sh in both guests.
BENCH_CLIENTS = ('glmark2', 'glmark2-egl', 'glmark2-es2', 'glmark2-es2-wayland')
BENCH_SCENES = ('build', 'texture', 'desktop', 'buffer', 'terrain')
SWAP_CLIENTS = (1, 2, 4, 8)
SCENE_SECONDS = 2


def prepare_xwayland(desktop):
    # Install a private activation probe before the login bus scans its
    # service directories. Only the activated child gets to create .x-probe.
    desktop.keyboard.type_text(
        "mkdir -p ~/.local/share/dbus-1/services; "
        "printf '%s\\n' '[D-BUS Service]' 'Name=org.tunix.XProbe' "
        "\"Exec=/bin/sh $HOME/.x-activate\" > ~/.local/share/dbus-1/services/org.tunix.XProbe.service; "
        "printf '%s\\n' 'xprop -root _NET_WORKAREA > ~/.x-probe' "
        "'exec dbus-test-tool echo --name=org.tunix.XProbe' > ~/.x-activate; ")


def measure_keys(results, rfb, samples, start, retire):
    """Compare two pre-painted 96x64 windows on the same running desktop."""
    from wayland_latency import observe
    from wayland_latency_summary import report

    workloads = (('x11', f'x11-roundtrip --keys {samples}'),
                 ('wayland', f'wayland-latency gui {samples} 0 idle'))
    result = {}
    for name, command in workloads:
        start(name, command)
        path = results / f'{name}-keys.jsonl'
        with socket.socket(socket.AF_UNIX) as conn, path.open('w') as stream:
            conn.settimeout(5)
            conn.connect(str(rfb))
            observe(conn, None, None, samples, 1, stream)
        retire(name)
        result[name] = dict(count=samples, **report(path, samples=samples))
        print(f"{name} key-to-RFB {result[name]['rfb_observed']}", flush=True)
    (results / 'xwayland-keys.json').write_text(json.dumps(result, indent=2) + '\n')


def exercise(desktop):
    if desktop.suite == 'xwayland-benchmark':
        desktop.keyboard.type_text(
            "glxinfo -B > ~/.apps 2>&1 && x11-benchmark >> ~/.apps 2>&1 && " + marker(160) + " || tail ~/.apps\n")
        # Repeated full-screen RFB captures compete with the last scene.
        # Allow two seconds each for opaque and blended groups, and a second
        # per glmark2 client for setup. Only the guest's marker ends the run.
        time.sleep(4 * len(SWAP_CLIENTS)
                   + len(BENCH_CLIENTS) * (len(BENCH_SCENES) * SCENE_SECONDS + 1))
        desktop.expect((18, 201, 160), minimum=300, timeout=90)

        markers = {'x11': 163, 'wayland': 164}

        def start(name, command):
            desktop.keyboard.type_text(f'{command} >> ~/.apps 2>&1 && {marker(markers[name])}\n')

        def retire(name):
            desktop.keyboard.key('a')
            desktop.expect((18, 201, markers[name]), minimum=300)

        measure_keys(desktop.results, desktop.work / 'graphics.sock', 160, start, retire)
        return

    # The bus starts before the compositor. Its activated client must still
    # discover the same login's cookie and display without a running server.
    desktop.keyboard.type_text(
        "dbus-send --session --print-reply --dest=org.freedesktop.DBus "
        "/ org.freedesktop.DBus.StartServiceByName string:org.tunix.XProbe uint32:0 "
        "&& test -s ~/.x-probe && " + marker(154) + "\n")
    desktop.expect((18, 201, 154), minimum=300, timeout=15)
    # Launch from the actual Big Terminal, including whatever the login and
    # session supplied for DISPLAY, XAUTHORITY and the XKB search path.
    color = (37, 137, 58)
    desktop.keyboard.type_text(
        "xterm -fn fixed -geometry 110x36 -bg '#25893a' -e sh -c "
        "'test -t 0 && read word && echo input:$word > ~/.apps && "
        "cat ~/.x-probe >> ~/.apps && xprop -root _NET_WORKAREA >> ~/.apps && exec sh'; "
        + marker(155) + "\n")
    desktop.expect(color, timeout=15)
    desktop.check_lock(color)
    desktop.keyboard.type_text('xwayland\n')
    desktop.check_taskbar(color)
    desktop.expect((18, 201, 155), minimum=300)
    if desktop.renderer == 'egl':
        desktop.keyboard.type_text(
            "x11-present >> ~/.apps 2>&1 && " + marker(156) + " || cat ~/.apps\n")
        desktop.expect((41, 74, 222), timeout=12, minimum=32000)
        desktop.expect((18, 201, 156), minimum=300)
    for index, (api, backend) in enumerate(x11_loaders(desktop.renderer), 157):
        force = 'LIBGL_ALWAYS_SOFTWARE=1 ' if desktop.renderer == 'egl' and backend == 'local' else ''
        desktop.keyboard.type_text(
            f"{force}x11-gl {api} {backend} >> ~/.apps 2>&1 && " + marker(index) + " || cat ~/.apps\n")
        desktop.expect((217, 57, 63), timeout=12, minimum=43000)
        desktop.expect((33, 182, 194), minimum=11000)
        desktop.expect((18, 201, index), minimum=300)
    if desktop.renderer == 'egl':
        x11_recovery(desktop)
    desktop.keyboard.type_text(
        "glxinfo -B >> ~/.apps 2>&1 && " + marker(161) + " || cat ~/.apps\n")
    desktop.expect((18, 201, 161), minimum=300, timeout=15)


def x11_loaders(renderer):
    for backend in (('gpu', 'local') if renderer == 'egl' else ('local',)):
        for api in ('glx', 'egl'):
            yield api, backend


def x11_recovery(desktop):
    # This disposable login has one X server. Interrupt it during active
    # rendering. Its original GLX connection must close, the native terminal
    # must survive, and a new X connection must work without a second login.
    desktop.keyboard.type_text(
        'glxgears > ~/.gears 2>&1 & gears=$!; sleep 3; '
        'server=$(ps -A -o pid= -o comm= | while read p name; do '
        '[ "$name" = Xwayland ] && echo "$p"; done); '
        'kill -9 "$server" && wait "$gears"; echo "gears:$?" >> ~/.apps; '
        'sleep 1; ' + marker(162) + '\n')
    # The lit front faces are red, green and blue. Tolerate lighting
    # differences across GL implementations, and require a visible window
    # before concluding that the crash interrupted an active client.
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        rgb = desktop.frame()[2]
        primaries = [0, 0, 0]
        for i in range(0, len(rgb) - 2, 12):
            r, g, b = rgb[i:i + 3]
            primaries[0] += r > 140 and g < 60 and b < 32
            primaries[1] += g > 140 and r < 32 and b < 90
            primaries[2] += b > 160 and r < 80 and g < 80
        if min(primaries) > 200:
            break
        time.sleep(.05)
    else:
        raise RuntimeError('glxgears did not appear before Xwayland restart')
    capture(desktop, 'glxgears')
    desktop.expect((18, 201, 162), timeout=10, minimum=300)


def swap_rates(report, renderer, prefix):
    """Report throughput, client CPU cost and Jain fairness over each simultaneous group."""
    runs = []
    for size, frames, start, elapsed, cpu, driver in re.findall(
            rf'^Wayland {prefix}swaps (\S+) frames=(\d+) start=(\d+) elapsed=(\d+) cpu=(\d+) ns '
            r'renderer=(.+)$', report, re.M):
        if size != '640x480' or driver != renderer:
            raise RuntimeError('mismatched Wayland swap workload')
        frames, start, elapsed, cpu = map(int, (frames, start, elapsed, cpu))
        if min(frames, cpu) <= 0 or elapsed < 2_000_000_000:
            raise RuntimeError('invalid Wayland swap sample')
        runs.append(dict(frames=frames, start_ns=start, elapsed_ns=elapsed, cpu_ns=cpu,
                         submissions_per_second=frames * 1e9 / elapsed))
    if len(runs) != sum(SWAP_CLIENTS):
        raise RuntimeError('expected solo and concurrent Wayland swaps')
    scaling = {}
    previous = 0
    for count in SWAP_CLIENTS:
        group, runs = runs[:count], runs[count:]
        starts = [r['start_ns'] for r in group]
        ends = [r['start_ns'] + r['elapsed_ns'] for r in group]
        overlap = min(ends) - max(starts)
        span = max(ends) - min(starts)
        if previous > min(starts) or overlap < span / 2:
            raise RuntimeError('insufficient Wayland swap concurrency')
        previous = max(ends)
        rates = [r['submissions_per_second'] for r in group]
        frames = sum(r['frames'] for r in group)
        scaling[str(count)] = dict(
            clients=group, overlap_ns=overlap, elapsed_ns=span,
            submissions_per_second=frames * 1e9 / span,
            client_cpu_ns_per_swap=sum(r['cpu_ns'] for r in group) / frames,
            fairness=sum(rates)**2 / (count * sum(rate**2 for rate in rates)))
    return scaling


def collect_x11_benchmark(report, directory, *, compositor_log=''):
    """Parse the common Linux and Tunix workload. Reject software fallback."""
    timing = re.search(r'XCB GetGeometry n=(\d+) p50=(\d+) p95=(\d+) p99=(\d+) ns', report)
    create = re.search(r'XCB create\+destroy n=(\d+) mean=(\d+) ns', report)
    uploads = re.findall(r'(\d+) reps @\s+([\d.]+) msec \(\s*([\d.]+)/sec\): '
                         r'((?:Shm)?PutImage) 100x100 square', report)
    if not timing or not create or [r[3] for r in uploads] != ['PutImage', 'ShmPutImage']:
        raise RuntimeError('missing XCB or x11perf result: ' + report)
    driver = re.search(r'^OpenGL renderer string: (.+)$', report, re.M)
    if not driver or 'Accelerated: yes' not in report or 'direct rendering: Yes' not in report:
        raise RuntimeError('GLX did not report an accelerated renderer')
    stats = dict(zip(('count', 'p50_ns', 'p95_ns', 'p99_ns'), map(int, timing.groups())))
    if (stats['count'] <= 0 or stats['count'] != int(create[1]) or
            not 0 < stats['p50_ns'] <= stats['p95_ns'] <= stats['p99_ns'] or
            int(create[2]) <= 0):
        raise RuntimeError('invalid XCB sample counts or timings')
    out = dict(get_geometry=stats, create_destroy_count=int(create[1]),
               create_destroy_mean_ns=int(create[2]), wayland={}, uploads={}, scenes={})
    print(f'XCB GetGeometry {stats}, create+destroy {create[2]} ns')
    trips = re.findall(r'^Wayland (\w+) n=(\d+) mean=(\d+) p50=(\d+) p95=(\d+) p99=(\d+) '
                       r'cpu=(\d+) ns$', report, re.M)
    if [t[0] for t in trips] != ['sync', 'commit', 'descriptor']:
        raise RuntimeError('incomplete Wayland round trips')
    for op, *values in trips:
        count, mean, p50, p95, p99, cpu = map(int, values)
        if count != int(trips[0][1]) or min(count, mean, cpu) <= 0 or not 0 < p50 <= p95 <= p99:
            raise RuntimeError('invalid Wayland timings for ' + op)
        out['wayland'][op] = dict(count=count, mean_ns=mean, p50_ns=p50, p95_ns=p95,
                                  p99_ns=p99, cpu_ns=cpu)
        print(f'Wayland {op}', out['wayland'][op])
    scaling = swap_rates(report, driver[1], '')
    blended = swap_rates(report, driver[1], 'translucent ')
    out['wayland'].update(swaps=scaling['1']['clients'][0], concurrent_swaps=scaling['2'],
                          swap_scaling=scaling, translucent_scaling=blended)
    for mode, group in (('default', scaling), ('translucent', blended)):
        for count, result in group.items():
            print('Wayland swaps', mode, count, round(result['submissions_per_second']),
                  'per second, fairness', round(result['fairness'], 4))
    # Session-wide TVVT counters. A reference compositor or an older
    # provider need not implement the optional registration protocol.
    slots = re.findall(r'^Desktop slots: registrations=(\d+) attachments=(\d+) acquisitions=(\d+)',
                       compositor_log, re.M)
    if slots:
        registrations, attachments, acquisitions = map(int, slots[0])
        if len(slots) != 1 or acquisitions > attachments or (attachments and not registrations):
            raise RuntimeError('inconsistent Wayland presentation counters')
        out['wayland']['slots'] = dict(registrations=registrations, attachments=attachments,
                                       acquisitions=acquisitions)
        print('Wayland presentation', out['wayland']['slots'])
    for count, ms, rate, name in uploads:
        if count != uploads[0][0] or min(int(count), float(ms), float(rate)) <= 0:
            raise RuntimeError('inconsistent x11perf uploads: ' + name)
        out['uploads'][name] = dict(count=int(count), mean_ms=float(ms), per_second=float(rate))
        print(f'{name} 100x100 {rate}/s')
    runs = re.findall(r'^Begin (glmark2[\w-]*)$(.*?)^End \1$', report, re.M | re.S)
    if tuple(name for name, _ in runs) != BENCH_CLIENTS:
        raise RuntimeError('missing, duplicated or out-of-order glmark2 runs')
    for name, run in runs:
        renderer = re.search(r'GL_RENDERER:\s*(.+)', run)
        size = re.search(r'Surface Size:\s*(.+)', run)
        if not renderer or renderer[1] != driver[1] or not size or size[1] != '640x480 windowed':
            raise RuntimeError('mismatched renderer or surface for ' + name)
        scenes = re.findall(rf'^\[(\w+)\] duration={SCENE_SECONDS}: FPS: (\d+) '
                            r'FrameTime: ([\d.]+) ms Frames: (\d+)$', run, re.M)
        if tuple(m[0] for m in scenes) != BENCH_SCENES or not all(
                int(fps) > 0 and int(frames) > 0 for _, fps, _, frames in scenes):
            raise RuntimeError(f'incomplete {name}: ' + run)
        out['scenes'][name] = dict(renderer=renderer[1], surface=size[1], results=[
            dict(scene=kind, fps=int(fps), frame_ms=float(ms), frames=int(frames))
            for kind, fps, ms, frames in scenes])
        print(f'{name} {renderer[1]} ' + ', '.join(f'{m[0]} {m[1]} fps' for m in scenes))
    (directory / 'xwayland.json').write_text(json.dumps(out, indent=2) + '\n')


def collect(desktop, report):
    if desktop.suite == 'xwayland-benchmark':
        log = desktop.serial.read_text(errors='replace')
        if 'first direct DRI3 Present' not in log:
            raise RuntimeError('expected direct DRI3 Present: ' + report)
        return collect_x11_benchmark(report, desktop.results, compositor_log=log)
    areas = [line for line in report.splitlines() if line.startswith('_NET_WORKAREA(CARDINAL)')]
    if 'input:xwayland' not in report.splitlines() or len(areas) != 2 or areas[0] != areas[1]:
        raise RuntimeError('Xterm input or D-Bus display mismatch: ' + report)
    if desktop.renderer == 'egl':
        log = desktop.serial.read_text(errors='replace')
        for marker in ('Tunix EGL Glamor, provider ', 'first native GPU snapshot',
                       'first DRI3 private resolve', 'first direct DRI3 Present'):
            if 'Xwayland: ' + marker not in log:
                raise RuntimeError('Xwayland missed ' + marker)
        if 'Direct DRI3 Present passed' not in report:
            raise RuntimeError('DRI3 image exchange failed: ' + report)
        print('PASS: Glamor, immutable DRI3 exchange, X Sync, private drawing and direct Present pixels')
    for api, backend in x11_loaders(desktop.renderer):
        name = 'GLX' if api == 'glx' else 'EGL-X11'
        if f'{name} {backend} passed' not in report:
            raise RuntimeError(f'{name} {backend} presentation failed: ' + report)
    if 'direct rendering: Yes' not in report or 'OpenGL renderer string:' not in report:
        raise RuntimeError('glxinfo did not find a direct renderer: ' + report)
    if desktop.renderer == 'egl':
        if log.count('Xwayland: Tunix EGL Glamor, provider ') < 2 or 'gears:1' not in report:
            raise RuntimeError('failed to recover GLX after Xwayland exit: ' + report)
        print('PASS: live glxgears disconnect and accelerated Xwayland replacement')
    print('PASS: GLX and EGL-X11 rendering, resize and visible pixel orientation')
    print('PASS: D-Bus X11 activation, Xterm via Big Terminal, lock, PTY input and Quickshell task controls')
