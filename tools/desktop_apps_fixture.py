# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Drive desktop applications from a real seat and inspect their session report on the VT."""
import json
import os
import re
import subprocess
import time

from httpget_fixture import guest_command


def capture(desktop, name):
    width, height, pixels = desktop.frame()
    subprocess.run(['convert', 'ppm:-', str(desktop.results / f'{name}.png')],
                   input=f'P6\n{width} {height}\n255\n'.encode() + pixels, check=True)


def marker(index):
    # A terminal background is independent of the user's font and text rasterizer.
    return f"printf '\\033[48;2;18;201;{index}m            \\033[m\\n'"


def files_media(d):
    from iommu_test import qmp_commands
    from media_fixture import device_image

    def qmp(name, **args):
        qmp_commands(d.qmp, [(name, args)])

    def approve():
        y = (height - 92) // 4
        test = dict(minimum=width, rows=(y, y + 3))
        d.expect((104, 220, 236), **test)
        time.sleep(.09)
        d.keyboard.key('alt-y')
        d.expect((104, 220, 236), visible=False, **test)
        time.sleep(.4)

    # Locate the live window by its Trace border. Find the new device by
    # its USB icon. Neither the partition id nor the mount name is fixed.
    width, height, frame = d.frame()
    origin = frame.find(bytes((104, 220, 236)) * (width // 3))
    if origin < 0:
        raise RuntimeError('missing active file manager frame')
    top, left = divmod(origin // 3, width)
    disk, _ = device_image(d.work)
    qmp('blockdev-add', driver='raw', file={'driver': 'file', 'filename': str(disk.absolute())},
        **{'node-name': 'media'})
    qmp('device_add', driver='usb-storage', id='removable', bus='usb.0', port='2', drive='media')
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        _, _, pixels = d.frame()
        def new_icon(y):
            pos = (y * width + left + 20) * 3
            # Artwork and transparency depend on the selected icon theme.
            return sum(pixels[x:x + 3] != frame[x:x + 3] for x in range(pos, pos + 48, 3)) >= 8
        row = next((y for y in range(top + 240, height) if new_icon(y)), None)
        if row:
            break
        time.sleep(.05)
    else:
        capture(d, 'files-no-media')
        raise RuntimeError('removable storage did not appear in Places')
    d.move_to(left + 72, row + 8)
    d.button('left')
    approve()
    capture(d, 'files-mounted')
    # The initial splitter width follows the login font. The eject control
    # is at the right edge of the highlighted media row.
    _, _, pixels = d.frame()
    y = row + 8
    selection = bytes((104, 220, 236))
    def selected(x):
        pos = (y * width + x) * 3
        return pixels[pos:pos + 3] == selection
    edge = next((x for x in range(width // 2, left, -1) if selected(x)), None)
    if edge is None:
        raise RuntimeError('mounted storage selection missing')
    d.move_to(edge - 12, y)
    d.button('left')
    approve()
    qmp('device_del', id='removable')
    time.sleep(.4)
    capture(d, 'files-unplugged')
    d.keyboard.key('alt-f4')
    d.expect((34, 39, 58), visible=False)
    print('PASS: live Places mount and unmount through both native prompts')


def files_drag(d):
    from iommu_test import qmp_commands

    def pointer(event):
        qmp_commands(d.qmp, [('input-send-event', {'events': [event]})])
        time.sleep(.06)

    k = d.keyboard
    k.type_text('mkdir left right; echo drag-proof > left/tunix.txt; pcmanfm-qt left\n')
    d.expect((34, 39, 58))
    for key in ('meta_l-left', 'ctrl-n', 'meta_l-right', 'ctrl-l'):
        k.key(key)
        time.sleep(.36)
    k.type_text('/home/tester/right\n')
    time.sleep(.4)
    # Locate the light paper of the one text-file icon. The font determines
    # the Places width, so an absolute starting point can drag the sidebar.
    width, _, frame = d.frame()
    paper = frame.find(bytes((228, 228, 228)) * 16)
    y, x = divmod(paper // 3, width)
    if paper < 0 or x >= width // 2:
        capture(d, 'files-drag-source')
        raise RuntimeError('missing text document icon in the left view')
    # Move to the same position in the empty tile, splitting motion into
    # reports below the relative pointer limit.
    d.move_to(x + 12, y + 18)
    pointer({'type': 'btn', 'data': {'button': 'left', 'down': True}})
    for step in range(0, width // 2, 96):
        pointer({'type': 'rel', 'data': {'axis': 'x', 'value': min(96, width // 2 - step)}})
    pointer({'type': 'btn', 'data': {'button': 'left', 'down': False}})
    time.sleep(.3)
    capture(d, 'files-drop')
    k.key('down')
    k.key('ret')
    time.sleep(.55)
    capture(d, 'files-copy')
    k.key('alt-f4')
    time.sleep(.35)
    k.key('alt-f4')
    d.expect((34, 39, 58), visible=False)
    k.type_text('test -e left/tunix.txt && cat right/tunix.txt >> ~/.apps\n')


def files(d):
    k = d.keyboard
    benchmark = d.suite == 'files-benchmark'
    k.type_text('gtk-icons-probe > ~/.apps 2>&1; files-probe' + (' --benchmark' if benchmark else '') +
                ' >> ~/.apps 2>&1; echo probe:$? >> ~/.apps; ' + marker(148) + '\n')
    d.expect((18, 201, 148), timeout=300 if benchmark else 45, minimum=200)
    if benchmark:
        return

    k.key('meta_l-e')
    d.expect((34, 39, 58))
    time.sleep(.45)
    files_media(d)
    files_drag(d)
    # Start with no manager. The private session bus has to activate the
    # installed handler, open /etc and make fstab the current selection.
    base = (34, 39, 58)
    def file_manager(method, uri):
        k.type_text('dbus-send --session --print-reply --dest=org.freedesktop.FileManager1 '
                    '/org/freedesktop/FileManager1 org.freedesktop.FileManager1.' + method +
                    ' array:string:' + uri + ' string: >> ~/.apps 2>&1; echo ' + method +
                    ':$? >> ~/.apps\n')

    file_manager('ShowItems', 'file:///etc/fstab')
    d.expect(base)
    time.sleep(.48)
    capture(d, 'files-reveal')
    k.key('alt-ret')
    d.expect((51, 56, 74), minimum=85000)
    capture(d, 'files-properties')
    k.key('esc')
    d.expect((51, 56, 74), minimum=85000, visible=False)
    d.expect(base)
    k.key('ctrl-d')
    time.sleep(.22)
    k.key('ctrl-t')
    time.sleep(.17)
    k.key('ctrl-l')
    k.type_text('trash:///\n')
    time.sleep(.35)
    capture(d, 'files-trash')
    k.key('alt-f4')
    d.expect(base, visible=False)

    file_manager('ShowFolders', 'file:///etc')
    d.expect(base, minimum=85000)
    time.sleep(.25)
    capture(d, 'files-folders')
    k.key('alt-f4')
    d.expect(base, visible=False)
    file_manager('ShowItemProperties', 'file:///etc/fstab')
    d.expect((51, 56, 74), minimum=85000)
    capture(d, 'files-bus-properties')
    k.key('esc')
    d.expect((51, 56, 74), minimum=85000, visible=False)

    k.type_text('xdg-mime default geany.desktop text/x-tunix-probe && '
                'echo override:$(xdg-mime query default text/x-tunix-probe) >> ~/.apps; '
                'xdg-mime query default inode/directory >> ~/.apps; '
                'xdg-mime query default text/plain >> ~/.apps; '
                'echo payload > sample.txt; tar cf "two words.tar" sample.txt; '
                'xdg-open "two words.tar" >> ~/.apps 2>&1\n')
    d.expect(base)
    time.sleep(.36)
    capture(d, 'files-archive')
    k.key('alt-f4')
    d.expect(base, visible=False)
    k.type_text('(sleep 2; tvvt-shell --style bloom) &\n')
    time.sleep(.12)
    k.key('meta_l-e')
    d.expect(base)
    time.sleep(.35)
    capture(d, 'files-home')
    d.expect((237, 240, 252), minimum=50000)
    d.expect((255, 255, 255))
    capture(d, 'files-bloom')
    k.key('alt-f4')
    d.expect((255, 255, 255), visible=False)
    k.type_text('cat ~/.gtk-bookmarks ~/.config/gtk-3.0/bookmarks >> ~/.apps 2>/dev/null; '
                + marker(149) + '\n')
    d.expect((18, 201, 149), minimum=200)


def accounts(desktop):
    # Drive the Big Terminal through real input, including zsh job control.
    keyboard = desktop.keyboard
    # Set a background without printing text. Only the subsequent prompt
    # paints the cells, after the client has disabled echo. No timing guess.
    keyboard.type_text("printf '\\033[48;2;18;201;150m'; sudo -v && " + marker(151) + '\n')
    desktop.expect((18, 201, 150), minimum=550)
    keyboard.type_text(desktop.password + '\n')
    desktop.expect((18, 201, 151), minimum=200)
    # On this disposable root install a one-line prompt marker through the
    # noninteractive login path. Only a subsequent interactive root zsh will
    # read it. Do not overwrite any existing startup file.
    keyboard.type_text(
        "sudo -ni /bin/sh -c 'test \"$USER\" = root && test \"$PWD\" = /root && test -t 0 "
        "&& test -z \"$WAYLAND_DISPLAY\" "
        "&& test -z \"$DBUS_SESSION_BUS_ADDRESS\" && test -z \"$XDG_RUNTIME_DIR\" "
        "&& set -C && printf \"%s\\n\" \"$1\" > .zshrc' sh \"" + marker(152) + "\" && "
        "sudo -ni && echo returned:$USER > ~/.apps && sudo -k && " + marker(154) + '\n')
    desktop.expect((18, 201, 152), minimum=200, timeout=20)
    keyboard.type_text(
        '[[ -o interactive && -o login && -o monitor && $EUID = 0 && $PWD = /root ]] '
        '&& rm .zshrc && ' + marker(153) + ' && exit\n')
    desktop.expect((18, 201, 153), minimum=200)
    desktop.expect((18, 201, 154), minimum=200)
    if desktop.password in desktop.serial.read_text(errors='replace'):
        raise RuntimeError('desktop password reached the serial console')


def platform(desktop):
    # A failing program also prints the terminal marker, so distinguish it
    # from seeing actual pixels rendered by a confined child in a window.
    jobs = desktop.workers
    desktop.keyboard.type_text(
        f'platform-compile {jobs} > ~/.apps 2>&1; echo result:$? >> ~/.apps; ' +
        marker(151) + '\n')
    deadline = time.monotonic() + 120
    desktop.saw_tile = False
    while time.monotonic() < deadline:
        _, _, frame = desktop.frame()
        if not desktop.saw_tile and bytes((46, 188, 119)) * 200 in frame:
            desktop.saw_tile = True
            desktop.keyboard.key('alt-f4')
        if bytes((18, 201, 151)) * 30 in frame:
            return
        time.sleep(.02)
    capture(desktop, 'platform-timeout')
    raise RuntimeError('missing platform completion marker')


def supertuxkart(desktop):
    """Drive gameplay through the seat, then let the engine finish a profiling run."""
    # STK's profiler suppresses audio. Exercise the live mixer and pause menu
    # separately, then require a rendered frame count and clean GL teardown.
    base = ('SDL_VIDEODRIVER=wayland supertuxkart --windowed --screensize=960x540 '
            '--track=lighthouse --numkarts=3 ')
    log = ('grep -E "OpenGL renderer:|OpenGL version:|OpenAL error|fatal|Number of frames" '
           '~/.kart | tail -12 >> ~/.apps; ')
    desktop.keyboard.type_text(
        'audioctl stats > ~/.apps; ' + base + '--race-now > ~/.kart 2>&1; '
        'echo race:$? >> ~/.apps; ' + log + 'audioctl stats >> ~/.apps; ' + marker(213) + '\n')

    def wait_for_scene(description, predicate):
        # The 3D scene has a far richer palette than the static splash screen
        # or the dimmed pause overlay. Sample across the output so variations
        # in window placement, fonts and shader precision do not matter.
        deadline = time.monotonic() + 45
        while time.monotonic() < deadline:
            _, _, rgb = desktop.frame()
            colors = len({rgb[i:i + 3] for i in range(0, len(rgb), 3 * 19)})
            if predicate(colors):
                return colors
            time.sleep(.1)
        capture(desktop, 'race-failure')
        raise RuntimeError(f'SuperTuxKart failed to {description} (sampled {colors} colors)')

    scene = wait_for_scene('draw the race', lambda colors: colors > 9000)
    desktop.keyboard.key('up')
    desktop.keyboard.key('esc')
    wait_for_scene('pause', lambda colors: colors < scene // 2)
    desktop.keyboard.key('esc')
    wait_for_scene('resume', lambda colors: colors > scene * 2 // 3)
    desktop.keyboard.key('alt-f4')
    desktop.expect((18, 201, 213), minimum=128, timeout=20)
    desktop.keyboard.type_text(
        base + '--log=1 --profile-time=2 > ~/.kart 2>&1; echo profile:$? >> ~/.apps; ' +
        log + marker(214) + '\n')
    desktop.expect((18, 201, 214), minimum=128, timeout=90)


def exercise(desktop):
    if desktop.suite == 'firefox-live':
        from firefox import live
        return live.exercise(desktop)

    if desktop.suite == "display":
        from tvvt_display_fixture import exercise_display
        return exercise_display(desktop)

    if desktop.suite == "layout":
        from tvvt_editor_fixture import exercise_editor
        return exercise_editor(desktop)

    if desktop.suite == 'supertuxkart':
        return supertuxkart(desktop)
    if desktop.suite in ('xwayland', 'xwayland-benchmark'):
        import xwayland_fixture
        return xwayland_fixture.exercise(desktop)
    if desktop.suite == 'sound':
        import audio_desktop
        return audio_desktop.exercise(desktop)
    if desktop.suite == 'firefox-audio':
        from firefox import desktop as browser
        return browser.audio(desktop)
    if desktop.suite == 'firefox':
        from firefox import desktop as browser
        return browser.exercise(desktop)
    if desktop.suite == 'platform-benchmark':
        platform(desktop)
    elif desktop.suite == 'settings':
        import settings_fixture
        settings_fixture.exercise(desktop)
    elif desktop.suite == 'accounts':
        accounts(desktop)
    elif desktop.suite.startswith('launcher'):
        import launcher_fixture
        launcher_fixture.exercise(desktop)
    else:
        files(desktop)


def collect(desktop):
    if desktop.suite == 'firefox-live':
        from firefox import live
        return live.collect(desktop)

    if desktop.suite == "display":
        from tvvt_display_fixture import collect_display
        return collect_display(desktop)

    if desktop.suite == 'layout':
        report = guest_command(desktop.qmp, desktop.serial,
                               "cat ~/.config/tvvt-shell/layout.json", timeout=12)
        (desktop.results / 'layout.log').write_text(report)
        config, _ = json.JSONDecoder().raw_decode(report[report.index('{'):])
        zones = config['panels'][0]['zones']
        options = next((w.get('settings', {}).get('custom') for w in zones['end']
                        if w['type'] == 'ext.counter'), None)
        if options != dict(step=10, caption='Tally', show=False, action='Subtract'):
            raise RuntimeError(f'widget option round trip failed: {options!r}')
        if (config['panels'][0]['edge'] != 'top'
                or not any(item['type'] == 'clock' for item in zones['end'])
                or not any(item['type'] == 'clock' for item in config['desktop'])):
            raise RuntimeError('editor did not persist all edits: ' + report)
        return
    # Negative WebGL tests deliberately trigger very large shader diagnostics.
    # Keep them in the guest log and send the verdicts over the serial link.
    cts = desktop.suite == 'firefox' and os.getenv('FIREFOX_WEBGL_SOURCE')
    command = ("grep -E '^Firefox |^SpiderMonkey |^browser:|tunix [^:]+: operation|GFX1-|"
               "Driver error unexpected|^SEGV$|^ABRT$' ~/.apps" if cts
               else 'cat ~/.apps')
    report = guest_command(desktop.qmp, desktop.serial, command, timeout=60 if cts else 12)
    report = report.replace('\r', '')
    (desktop.results / f'{desktop.suite}.log').write_text(report)
    if desktop.suite == 'supertuxkart':
        audio = [int(n) for n in re.findall(r'^audio: .*?\bframes=(\d+)', report, re.M)]
        frames = re.search(r'Number of frames: ([1-9]\d*) .*Average FPS: ([\d.]+)', report)
        if (not {'race:0', 'profile:0'} <= set(report.splitlines()) or not frames
                or 'OpenGL renderer:' not in report or 'OpenAL error' in report
                or len(audio) != 2 or audio[1] <= audio[0]):
            raise RuntimeError('SuperTuxKart failed native gameplay checks: ' + report)
        print(f'PASS: SuperTuxKart Wayland race, pause/resume, {audio[1] - audio[0]} audio frames, '
              f'{frames[1]} profile frames at {frames[2]} FPS and clean exit')
        return
    if desktop.suite in ('xwayland', 'xwayland-benchmark'):
        import xwayland_fixture
        return xwayland_fixture.collect(desktop, report)
    if desktop.suite == 'sound':
        import audio_desktop
        return audio_desktop.collect(report)
    if desktop.suite == 'firefox-audio':
        if 'browser:0' not in report.splitlines() or not re.search(r'audio: .*frames=[1-9]', report):
            raise RuntimeError('Firefox did not submit PCM to the native mixer: ' + report)
        return
    if desktop.suite == 'firefox':
        from firefox import desktop as browser
        return browser.collect(desktop, report)
    if desktop.suite == 'platform-benchmark':
        required = ('platform desktop callbacks=16', 'platform verified mode=direct workers=4',
                    'result:0')
        if (not all(key in report.splitlines() for key in required)
                or not re.search(rf'platform compiled jobs={desktop.workers} rounds=[1-9][0-9]*', report)
                or not desktop.saw_tile):
            raise RuntimeError(f'platform: tile={desktop.saw_tile}\n{report}')
        print('PASS: supervised worker pixels, TVVT callbacks, IPC and native compilation')
        return
    if desktop.suite == 'settings':
        import settings_fixture
        settings_fixture.collect(desktop, report)
        return
    if desktop.suite == 'accounts':
        if 'returned:tester' not in report.splitlines():
            raise RuntimeError('Big Terminal did not retain the original account')
        print('PASS: nested sudo in the Big Terminal and return to unprivileged TVVT')
        return
    if desktop.suite.startswith('launcher'):
        import launcher_fixture
        launcher_fixture.collect(desktop, report)
        return
    required = ['GTK PASS shared SVG icons', 'FILES PASS live create move delete jpeg png', 'FILES PASS trash restore',
                'FILES PASS churn', 'FILES PASS copy batch', 'FILES PASS complete', 'probe:0']
    if desktop.suite == 'files-benchmark':
        required += ['FILES PASS cancel and copy over 2 GiB', 'FILES enumerate count=100000',
                     'FILES names count=100000', 'FILES icons count=100000',
                     'FILES PASS streamed navigation reload retire']
    else:
        required += ['FILES PASS installed and native translations',
                     'drag-proof', 'ShowItems:0', 'ShowFolders:0', 'ShowItemProperties:0',
                     'pcmanfm-qt.desktop', 'geany.desktop', 'file:///etc ', 'override:geany.desktop']
    for token in required:
        if token not in report:
            raise RuntimeError(f'missing {token!r} in desktop app report\n' + report)
    metrics = {}
    for row in report.splitlines():
        if not row.startswith('FILES '):
            continue
        first = re.search(r' \w+=\d+', row)
        if first:
            metrics[row[:first.start()]] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', row)}
        print(row)
    (desktop.results / f'{desktop.suite}.json').write_text(json.dumps(metrics, indent=2) + '\n')
