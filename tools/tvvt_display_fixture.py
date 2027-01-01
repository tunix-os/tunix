# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise real Qt Display settings through QEMU's input devices."""
import re
import subprocess
import time

from desktop_apps_fixture import capture, marker
from httpget_fixture import guest_command
from iommu_test import qmp_commands
from launcher_fixture import CANVAS
from terminal_fixture import has_shell_prompt


def exercise_display(d):
    key = d.keyboard.key
    text = d.keyboard.type_text

    def screen(name, delay=.4):
        time.sleep(delay)
        capture(d, name)

    def wait(line, start, timeout=8):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if line in d.serial.read_bytes()[start:]:
                return
            time.sleep(.08)
        screen('failed')
        raise RuntimeError(f'missing display transition {line}')

    def side(name):
        w, h, pixels = d.frame(secondary=True)
        subprocess.run(['convert', 'ppm:-', str(d.results / f'{name}.png')],
                       input=f'P6\n{w} {h}\n255\n'.encode() + pixels, check=True)
        return w, h, pixels

    def set_option(letter, *keys):
        key('alt-' + letter)
        time.sleep(.08)
        for item in keys:
            key(item)

    def apply(name, confirm='alt-y'):
        # The vertical draft starts at 100% with the primary at the origin.
        # Click both sides of the compositor dialog via the real USB device.
        def decide(action):
            if name == 'vertical':
                width, height, _ = d.frame()
                d.move_to(width // 2 + (-120 if action == 'alt-y' else 120),
                          (height - 92) // 4 + 62)
                d.button('left')
            else:
                key(action)

        key('alt-a')
        screen(name + '-ask', .33)
        start = d.serial.stat().st_size
        decide('alt-y')
        wait(b'Display preview active', start)
        screen(name + '-preview', .5)
        if name == 'hidpi':
            d.expect(color, rows=(75, 79), minimum=2500, secondary=True)
            if side('hidpi-side')[:2] != (3840, 2160):
                raise RuntimeError('physical 4K mode did not take effect')
        elif name == 'preset':
            if side('preset-side')[:2] == (1280, 800):
                raise RuntimeError('selecting an advertised EDID size did not resize scanout')
        elif name == 'main-off':
            side('temporary-primary')
        if confirm == 'vt':
            earlier = d.serial.read_bytes().count(b'All native outputs ready')
            key('ctrl-alt-f12')
            d.expect(color, panel=True, visible=False)
            key('ctrl-alt-f12')
            d.await_resume(earlier)
        elif confirm:
            decide(confirm)
        wait(b'Display layout confirmed' if confirm == 'alt-y' else b'Display layout rolled back',
             start, 9 if confirm else 20)
        screen(name, .65)

    # QEMU suppresses the first unplug when its cached UI info is still
    # all zeros. Publish the connected viewer before requesting withdrawal.
    d.change_viewer(0, 1920, 1080, None)
    d.change_viewer(1, 1280, 800, None)
    time.sleep(.45)
    text('tvvt-desktop-probe --check-displays; echo guards:$? > ~/.apps; '
         'tvvt-settings --page display >> ~/.apps 2>&1; echo display:$? >> ~/.apps\n')
    d.expect(CANVAS, minimum=20000, rows=(200, 840), timeout=15)
    screen('config', .8)
    key('alt-i')
    screen('identify')
    side('identify-side')

    # Drag the right-hand rectangle down and left with the relative USB
    # mouse. Its top must meet the first display's lower edge exactly.
    d.move_to(1200, 380)

    def mouse(*events):
        qmp_commands(d.qmp, [('input-send-event', {'events': list(events)})])
        time.sleep(.08)

    mouse({'type': 'btn', 'data': {'button': 'left', 'down': True}})
    for _ in range(2):
        mouse({'type': 'rel', 'data': {'axis': 'x', 'value': -100}},
              {'type': 'rel', 'data': {'axis': 'y', 'value': 74}})
    mouse({'type': 'btn', 'data': {'button': 'left', 'down': False}})
    start = d.serial.stat().st_size
    apply('vertical', 'esc')
    if not re.search(rb'logical=1280x800 origin=\d+,1080 ', d.serial.read_bytes()[start:]):
        raise RuntimeError('display did not snap to the lower edge')
    # Park the requesting window along with its output. Confirmation
    # must remain possible on the new primary and restore focus on revert.
    set_option('d', 'home')
    set_option('r', 'end')
    apply('main-off', 'esc')
    d.expect(CANVAS, minimum=20000, rows=(200, 840))
    set_option('d', 'home')
    set_option('s', 'down')
    set_option('x', 'end')
    apply('mixed')
    color = d.panels[d.panel][1]
    d.expect(color, rows=(45, 49), minimum=1500)
    d.expect(color, rows=(37, 40), minimum=1100, secondary=True)
    for steps, percent in ((1, 150), (2, 175), (3, 200)):
        set_option('s', *(['down'] * steps))
        apply(f'reject-{percent}', 'vt' if percent == 175 else 'esc')
        d.expect(color, rows=(45, 49), minimum=1500)

    # An unplug invalidates the submitted snapshot, including its old mode
    # indices. The original pair's saved preference should survive replug.
    start = d.serial.stat().st_size
    set_option('s', 'down')
    key('alt-a')
    time.sleep(.35)
    key('alt-y')
    wait(b'Display preview active', start)
    d.change_viewer(1, 0, 0, rb'Disconnected TUNIX-')
    wait(b'Display layout rolled back', start)
    d.change_viewer(1, 1280, 800, rb'Monitor .* logical=1280x800')
    d.expect(color, rows=(45, 49), minimum=1500)
    d.expect(color, rows=(37, 40), minimum=1100, secondary=True)
    screen('reattached', .8)
    # Use the map on the newly scaled desktop. The second rectangle
    # sits to the right of the first, inside the Settings window.
    d.move_to(1130, 355)
    d.button('left')
    screen('map-select', .25)
    set_option('r', 'down')
    screen('map-mirror', .18)
    apply('mirror')
    w, h, pixels = side('mirror-side')
    if pixels.count(bytes(CANVAS)) < 100000:
        raise RuntimeError('the side monitor did not receive the primary settings window')

    def remove_primary(name):
        # A mirror has no scene, while an off connector has no scanout at
        # all. Either must take the active workspace when it is all we have.
        d.change_viewer(0, 0, 0, rb'Promoted surviving display ')
        d.expect(CANVAS, minimum=20000, rows=(200, 640), secondary=True)
        d.expect(color, rows=(37, 40), minimum=1100, secondary=True)
        time.sleep(.35)
        side(name + '-only')
        d.change_viewer(0, 1920, 1080, rb'Restored display layout')
        d.expect(CANVAS, minimum=20000, rows=(200, 840))
        d.expect(color, rows=(45, 49), minimum=1500)
        screen(name + '-restored')
        set_option('d', 'end')

    remove_primary('mirror')
    set_option('r', 'end')
    apply('off')
    side('off-side')
    remove_primary('off')
    set_option('r', 'home', 'down')
    apply('extend')
    d.expect(color, rows=(37, 40), minimum=1100, secondary=True)

    # The first choice is the current size. Exercise the next size offered
    # by this viewer without assuming any particular EDID or ordering.
    set_option('u', 'home', 'down')
    apply('preset', 'esc')
    if d.frame(secondary=True)[:2] != (1280, 800):
        raise RuntimeError('the EDID preset survived rollback')

    def custom(width, height):
        set_option('u', 'end')
        for value in (width, height):
            key('tab')
            key('ctrl-a')
            text(str(value))
        # Leave focus on the height field. Alt+A must commit that edit.

    custom(3840, 2160)
    set_option('s', 'end', 'up')
    apply('hidpi', 'esc')
    if d.frame(secondary=True)[:2] != (1280, 800):
        raise RuntimeError('previous physical mode did not return after revert')
    custom(1440, 900)
    screen('custom')
    apply('resize')
    if side('resize-side')[:2] != (1440, 900):
        raise RuntimeError('physical scanout dimensions did not follow the virtual mode')
    set_option('o', 'down')
    set_option('s', 'end')
    apply('timeout', None)
    d.expect(color, rows=(37, 40), minimum=1100, secondary=True)
    key('ctrl-w')
    time.sleep(.5)

    # Change policy from within an X client. The active server keeps its
    # coordinate grid through the transition. Its child must remain usable.
    text("xterm -fn fixed -geometry 110x36 -bg '#25893a' -e sh -c "
         "'xprop -root _NET_WORKAREA RESOURCE_MANAGER >> ~/.apps; "
         "xrandr --current >> ~/.apps; printf \"\\033[?1000h\\033[?1016h\"; "
         "read -r pointer; echo pointer:$pointer >> ~/.apps; read word; echo x11:$word >> ~/.apps; "
         "tvvt-settings --page display; xprop -root RESOURCE_MANAGER >> ~/.apps; "
         "read word; echo alive:$word >> ~/.apps'; " + marker(162) + "\n")
    d.expect((37, 137, 58), timeout=15)
    screen('x11')
    # Keep one X client alive across a 125% -> 100% -> 125% round trip.
    # Its reference DPI stays fixed. Its physical footprint must change
    # on each crossing, with no second upscale or clipped client area.
    green = bytes((37, 137, 58))
    original = d.frame()[2].count(green)
    for head, direction, ratio in ((1, 'right', .8), (0, 'left', 1.0)):
        target = original * ratio * ratio
        key('meta_l-shift-' + direction)
        until = time.monotonic() + 6
        while True:
            area = d.frame(secondary=head)[2].count(green)
            if abs(area - target) <= .04 * target:
                break
            if time.monotonic() >= until:
                raise RuntimeError(f'X client on head {head} covered {area} pixels, expected {target}')
            time.sleep(.04)
        d.expect((37, 137, 58), visible=False, secondary=1 - head, minimum=800)
    # SGR-Pixels reports the click in the X client's pixel coordinates.
    # On the primary, its reference scale matches the physical density.
    w, _, data = d.frame()
    start = data.find(green * 100)
    if start < 0:
        raise RuntimeError('could not measure X client bounds')
    left, top = start // 3 % w, start // (3 * w)
    x, y = (left + 420) * 4 // 5, (top + 280) * 4 // 5
    d.x11_click = (x * 5 // 4 - left, y * 5 // 4 - top)
    d.move_to(x, y)
    d.button('left')
    key('ret')
    text('keyboard\n')
    d.expect(CANVAS, minimum=20000, rows=(200, 840), timeout=15)
    time.sleep(.45)
    set_option('x', 'home')
    apply('x11-change')
    key('ctrl-w')
    d.expect((37, 137, 58))
    time.sleep(.35)
    text('changed\n')
    d.expect((18, 201, 162), minimum=300)


def collect_display(d):
    report = guest_command(d.qmp, d.serial,
                           "cat ~/.apps ~/.config/tvvt-wc/displays/*.conf", timeout=12)
    (d.results / 'display.log').write_text(report)
    required = ('guards:0', 'display:0', 'TVVT-1 0', 'x11:keyboard', 'alive:changed', 'current 3720 x 1125',
                '_NET_WORKAREA(CARDINAL) = 0, 50, 3720, 1075', 'primary 1920x1080+0+0', '1800x1125+1920+0')
    if not all(item in report for item in required) or report.count(r'Xft.dpi:\t120') != 2:
        raise RuntimeError(report)
    click = re.search(r'pointer:.*?<0;(\d+);(\d+)M', report)
    if not click or any(abs(int(a) - b) > 5 for a, b in zip(click.groups(), d.x11_click)):
        raise RuntimeError(f'expected pointer at {d.x11_click}: {report}')

    # A real second session gets new leases and new X server state. Restore
    # dimensions and placement from preferences, never from old object IDs.
    gpu = ' --gpu' if d.renderer == 'egl' else ''
    start = d.serial.stat().st_size
    d.keyboard.type_text(f'TVVT_LOCK_STYLE=console TUNIX_DESKTOP_DEBUG=1 startwayland{gpu}; echo restore-exit:$?\n')
    color = d.panels[d.panel][1]
    d.expect(color, rows=(45, 49), minimum=1500, timeout=20)
    d.expect(color, rows=(37, 40), minimum=1100, timeout=10, secondary=True)
    if d.frame(secondary=True)[:2] != (1440, 900):
        raise RuntimeError('stored physical mode lost on login')
    time.sleep(.4)
    capture(d, 'restored')
    d.keyboard.type_text("xrandr --current > ~/.scaled && " + marker(163) + "\n")
    d.expect((18, 201, 163), minimum=300, timeout=15)

    # The client can disappear while TVVT is presenting the countdown. The
    # active preview must revert as soon as its owner exits, before timeout.
    d.keyboard.type_text("tvvt-settings --page display & p=$!; sleep 7; kill $p; wait $p\n")
    d.expect(CANVAS, minimum=20000, rows=(200, 840), timeout=6)
    time.sleep(.4)
    d.keyboard.key('alt-s')
    d.keyboard.key('end')
    d.keyboard.key('alt-a')
    time.sleep(.4)
    pos = d.serial.stat().st_size
    d.keyboard.key('alt-y')
    d.expect(color, rows=(94, 99), minimum=1500, timeout=4)
    capture(d, 'owner-exit-preview')
    d.expect(CANVAS, minimum=20000, rows=(200, 840), visible=False, timeout=9)
    d.expect(color, rows=(94, 99), minimum=1500, visible=False, timeout=3)
    d.expect(color, rows=(45, 49), minimum=1500)
    if b'Display layout rolled back' not in d.serial.read_bytes()[pos:]:
        raise RuntimeError('preview did not roll back after Settings closed')

    # Greet on the trusted console geometry, then restore the selected size
    # under a fresh display grant.
    earlier = d.serial.read_bytes().count(b'All native outputs ready')
    d.keyboard.key('meta_l-l')
    d.expect_protected()
    d.keyboard.type_text(d.password + '\n')
    d.await_resume(earlier)
    d.expect(color, rows=(45, 49), minimum=1500)
    d.expect(color, rows=(37, 40), minimum=1100, secondary=True)
    if d.frame(secondary=True)[:2] != (1440, 900):
        raise RuntimeError('stored physical mode lost after lock')
    d.keyboard.key('ctrl-alt-backspace')
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        output = d.serial.read_bytes()[start:].decode(errors='replace')
        if 'restore-exit:0' in output.splitlines() and has_shell_prompt(output):
            break
        time.sleep(.08)
    else:
        raise RuntimeError('display session did not return to the VT')
    scaled = guest_command(d.qmp, d.serial, 'cat ~/.scaled', timeout=10)
    (d.results / 'scaled.log').write_text(scaled)
    if not all(item in scaled for item in ('current 2976 x 900', 'primary 1536x864+0+0', '1440x900+1536+0')):
        raise RuntimeError(scaled)
    geometry = r'connected (?:primary )?([0-9]+x[0-9]+\+\d+\+\d+)'
    d.configurations = dict(applications=re.findall(geometry, report),
                            compositor=re.findall(geometry, scaled))
    check_stalled_preview(d, gpu, color)


def check_stalled_preview(d, gpu, color):
    """Freeze TVVT past its own timer. The independent seat owner must recover."""
    before = d.serial.stat().st_size
    d.keyboard.type_text('tvvt-desktop-probe --stall-preview & g=$!; '
                         f'TUNIX_DESKTOP_DEBUG=1 startwayland{gpu}; '
                         'wait $g; echo watchdog-test:$?\n')
    d.expect(color, rows=(45, 49), minimum=1500, timeout=20)
    time.sleep(.5)
    d.keyboard.type_text('tvvt-settings --page display\n')
    d.expect(CANVAS, minimum=20000, rows=(200, 840), timeout=5)
    time.sleep(.35)
    for item in ('alt-s', 'end', 'alt-a'):
        d.keyboard.key(item)
    time.sleep(.4)
    start = time.monotonic()
    d.keyboard.key('alt-y')
    d.expect(color, rows=(94, 99), minimum=1500, timeout=4)
    # During the pause there can be no cooperation from TVVT, even after
    # its normal 15 second confirmation deadline. Check both actual screens.
    time.sleep(5)
    capture(d, 'watchdog-preview')
    # ANSI 45 is magenta in the physical VT's VGA palette.
    end = d.expect((170, 0, 170), minimum=600, timeout=19)
    messages = d.serial.read_bytes()[before:]
    if (end - start < 17 or b'Preview compositor paused' not in messages or
            b'Preview compositor resumed' in messages):
        capture(d, 'unexpected-recovery')
        raise RuntimeError('expected recovery by display-srv with TVVT still paused')
    capture(d, 'watchdog-vt')
    if d.frame(secondary=True)[2].count(bytes(color)) > 1000:
        raise RuntimeError('secondary still presenting the old desktop')
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        out = d.serial.read_bytes()[before:].decode(errors='replace')
        if 'watchdog-test:0' in out.splitlines() and has_shell_prompt(out):
            d.configurations['watchdog_seconds'] = round(end - start, 2)
            return
        time.sleep(.1)
    raise RuntimeError('test compositor failed to resume after watchdog recovery')
