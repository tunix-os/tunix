# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise TVVT Settings from a local administrator or demo login on a disposable disk."""
import json
import re
import time
from desktop_apps_fixture import capture, marker
from launcher_fixture import CANVAS, start


def exercise(desktop):
    k = desktop.keyboard
    key = k.key
    text = k.type_text

    def screen(name, delay=.4):
        time.sleep(delay)
        capture(desktop, name)

    def unlock(password):
        key('alt-u')
        if not desktop.settings_demo:
            time.sleep(.23)
            text(password + '\n')
        time.sleep(.6)

    text("tvvt-settings --page users\n")
    desktop.expect(CANVAS, minimum=20000, rows=(200, 840), timeout=15)
    screen('users')
    unlock(desktop.password)
    key('alt-n')
    time.sleep(.2)
    text('timothy')
    key('alt-f')
    text('Timothy')
    key('alt-t')
    key('end')
    key('alt-p')
    text('new-test-phrase')
    key('alt-c')
    text('new-test-phrase')
    screen('new-user')
    key('alt-a')
    screen('created', 1.3)
    unlock(desktop.password)
    key('alt-f')
    key('ctrl-a')
    text('Timothy Test')
    key('alt-a')
    screen('updated', 1.2)
    key('ctrl-w')
    time.sleep(.4)
    if desktop.settings_demo:
        text("man man\n")
        screen('man-pager', 1.1)
        key('q')
        time.sleep(.35)
        text("makewhatis /usr/share/man >~/.index 2>&1; whatis usermod >>~/.index 2>&1; "
             "cat ~/.index; " + marker(167) + "\n")
        desktop.expect((18, 201, 167), minimum=200, timeout=18)
    text("mkdir -p ~/.config/tvvt-shell; printf '[CustomPalette]\\nraised=#522451\\n' >> ~/.config/tvvt-shell/settings.ini; "
         "qt-gui --follow-fonts >~/.qt-font 2>&1 & "
         "tvvt-gtk-probe --follow-font >~/.gtk-font 2>&1 & "
         "tvvt-settings --page datetime 2>~/.apps\n")
    desktop.expect(CANVAS, minimum=20000, rows=(200, 840), timeout=15)
    screen('locked')
    if not desktop.settings_demo:
        unlock('wrong-password')
        screen('denied', .85)
    unlock(desktop.password)
    screen('unlocked')
    key('alt-z')
    key('ctrl-a')
    text('Asia/Tokyo\n')
    key('alt-f')
    key('end')
    key('alt-s')
    key('ctrl-a')
    text('bad..name')
    key('alt-a')
    screen('invalid')
    key('alt-s')
    key('ctrl-a')
    text('time.example.org')
    key('alt-n')
    screen('selection')
    key('alt-m')
    time.sleep(.2)
    key('alt-d')
    text('2032')
    screen('manual')
    key('alt-a')
    screen('applied', 1.4)
    # Even a freshly approved edit must fail after the active seat is
    # revoked. Re-authenticating at the lock screen only resumes the login.
    unlock(desktop.password)
    key('alt-s')
    key('ctrl-a')
    text('stale.example.org')
    before = desktop.serial.read_bytes().count(b'All native outputs ready')
    key('meta_l-l')
    desktop.expect_protected()
    text('\n' if desktop.settings_demo else desktop.password + '\n')
    desktop.await_resume(before)
    time.sleep(.35)
    key('alt-a')
    screen('expired')
    key("ctrl-pgdn")  # User Management
    key("ctrl-pgdn")  # Sound
    key("ctrl-pgdn")  # Appearance
    key('alt-y')
    key('end')
    screen('controls')
    key('alt-u')
    key('alt-down')
    screen('font-choices')
    key('esc')
    key('home')
    key('down')
    key('tab')
    key('ctrl-a')
    text('16')
    key('alt-n')
    key('home')
    key('down')
    screen('fonts')
    key('ctrl-pgdn')
    key('alt-c')
    key('home')
    key('down')
    screen('terminal')
    key('alt-a')
    screen('saved')
    key('ctrl-w')
    time.sleep(.3)
    text("{ grep ^timothy: /etc/passwd; grep ^admin: /etc/group; test ! -f ~/.index || cat ~/.index; "
         "man -w usermod; man 8 useradd | grep timothy; man 1 man | head; "
         "info --output=- --node=Top info-stnd | head; cat /etc/time.conf; readlink /etc/localtime; date; tvvt-shell --status; "
         "cat ~/.qt-font ~/.gtk-font; qt-gui --fonts; tvvt-gtk-probe --font; "
         "test -f /etc/sv/sntp/down && echo disabled; "
         "cat ~/.config/tvvt-shell/settings.ini ~/.config/tunix-desktop/appearance.conf; } "
         ">> ~/.apps 2>&1; " + marker(163) + "\n")
    desktop.expect((18, 201, 163), minimum=200, timeout=12)
    # A launch by the panel has no controlling terminal. It must be able
    # to authenticate on its active physical login just like a PTY child.
    active = (87, 80, 118)  # Accent composited over our custom raised color.
    start(desktop, 'date time', name='launcher', active=active)
    key('ret')
    desktop.expect(active, minimum=14000, visible=False)
    desktop.expect(CANVAS, minimum=20000, rows=(200, 840))
    time.sleep(.4)
    unlock(desktop.password)
    key('alt-s')
    key('ctrl-a')
    text('pool.ntp.org')
    key('alt-f')
    key('home')
    key('alt-n')
    time.sleep(.24)
    key('alt-a')
    screen('restarted', 1.1)
    key('ctrl-w')
    time.sleep(.3)
    text("{ cat /etc/time.conf; test ! -f /etc/sv/sntp/down && echo enabled; "
         "tvvt-shell --status; } >>~/.apps; " + marker(164) + "\n")
    desktop.expect((18, 201, 164), minimum=200)
    if desktop.settings_demo:
        # Root can also inspect runit's live status. Exercise a server
        # replacement with automatic time still on through the whole edit.
        text("sv status sntp >>~/.apps; tvvt-settings --page datetime 2>>~/.apps\n")
        desktop.expect(CANVAS, minimum=20000, rows=(200, 840))
        time.sleep(.4)
        unlock('')
        key('alt-s')
        key('ctrl-a')
        text('time2.example.org')
        key('alt-a')
        screen('changed-server', 1.1)
        key('ctrl-w')
        time.sleep(.35)
        text("{ sv status sntp; cat /etc/time.conf; } >>~/.apps; " + marker(165) + "\n")
        desktop.expect((18, 201, 165), minimum=200)
    if any(secret in desktop.serial.read_text(errors='replace')
           for secret in (desktop.password, 'new-test-phrase')):
        raise RuntimeError('settings password reached the serial console')


def collect(desktop, report):
    if desktop.settings_demo and "edit a local login" not in report:
        raise RuntimeError(f"manual index lookup failed\n{report}")
    for value in ['timothy:x:', 'Timothy Test:/home/timothy', 'useradd -m -G admin timothy',
                  'usermod.8', 'info-stnd', 'disabled', 'enabled', 'format=24', 'server=pool.ntp.org', 'format=12',
                  'server=time.example.org', '/usr/share/zoneinfo/Asia/Tokyo', 'JST 2032',
                  'terminal.font=/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf']:
        if value not in report:
            raise RuntimeError(f'missing {value} in settings report\n{report}')
    if not re.search(r'^admin:x:[0-9]+:.*\btimothy\b', report, re.MULTILINE):
        raise RuntimeError('administrator membership missing')
    if 'switchIndicators=true' not in report:
        raise RuntimeError('switch preference was not saved')
    for mode in ['Live', 'New']:
        for value in ['Qt UI font DejaVu Sans 16px', 'Qt fixed font DejaVu Sans Mono 14px',
                      'GTK font DejaVu Sans 16px', 'Qt base #522451 switch=1', 'GTK base #522451']:
            if f'{mode} {value}' not in report:
                raise RuntimeError(f'missing {mode} {value} in settings report\n{report}')
    states = [json.loads(line) for line in report.splitlines() if line.startswith('{')]
    if desktop.settings_demo and ('server=time2.example.org' not in report or
                                  len(re.findall(r'^run: sntp: ', report, re.MULTILINE)) != 2):
        raise RuntimeError(f'failed to switch the running SNTP service\n{report}')
    if (len(states) != 2 or 'stale.example.org' in report or
            not re.fullmatch(r'\d{1,2}:\d{2} [AP]M', states[0]['clock']) or
            not re.fullmatch(r'\d{2}:\d{2}', states[1]['clock']) or
            any(s['font'] != 'DejaVu Sans' or s['fontPixels'] != 16 for s in states)):
        raise RuntimeError(f'unexpected desktop settings\n{report}')
    print('PASS: graphical administrative settings, live fonts, palettes and Qt switches')
