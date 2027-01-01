# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Exercise the shipped editor with real seat input and inspect its frames."""

import json
import subprocess
import time

from iommu_test import qmp_commands


def exercise_editor(desktop):
    w, h, _ = desktop.frame()

    def drag(x, y, u, v):
        desktop.move_to(x, y)

        def button(pressed):
            event = {'type': 'btn', 'data': {'down': pressed, 'button': 'left'}}
            qmp_commands(desktop.qmp, [('input-send-event', {'events': [event]})])

        button(True)
        time.sleep(.08)
        while (x, y) != (u, v):
            events = []
            dx, dy = [min(105, max(-105, value)) for value in (u-x, v-y)]
            for axis, delta in [('x', dx), ('y', dy)]:
                if delta:
                    events.append({'type': 'rel', 'data': {'axis': axis, 'value': delta}})
            qmp_commands(desktop.qmp, [('input-send-event', {'events': events})])
            time.sleep(.028)
            x, y = x + dx, y + dy
        button(False)
        time.sleep(.25)

    keys = desktop.keyboard
    panel = desktop.panels[desktop.panel][1]
    initial = desktop.serial.read_bytes().count(b'Desktop panel launched pid=')

    def record(name):
        time.sleep(.25)
        w, h, pixels = desktop.frame()
        subprocess.run(['convert', 'ppm:-', str(desktop.serial.with_suffix(f'.{name}.png'))],
                       input=f'P6\n{w} {h}\n255\n'.encode() + pixels, check=True)

    def tools(opened=True):
        desktop.expect(panel, rows=(80, 650), minimum=18000, visible=opened)

    keys.type_text("printf '\\033[2J\\033[H'\n")
    desktop.open_dashboard()
    desktop.move_to(w - 195, 232)
    desktop.button('left')
    record('editor')
    tools()
    # Try a malformed component first. A successful edit is still a draft
    # until the outer transaction commits. Then restore the native face.
    desktop.move_to(w // 2, 18)
    desktop.button('right')
    record('source')
    for name, code in [('invalid', 'not qml'),
                       ('binding', 'import QtQuick\nRectangle { color: missingColor }'),
                       ('valid', 'import QtQuick\nRectangle { color: "#d43eb7"\n'
                        'Component.onCompleted: console.log("Widget initialized")\n'
                        'MouseArea { anchors.fill: parent; onClicked: parent.color = "#3ed4b7" } }')]:
        keys.key('ctrl-a')
        keys.type_text(code)
        keys.key('ctrl-s')
        time.sleep(.75)
        record(name)
        if name != 'valid':
            desktop.expect((255, 146, 167), rows=(h // 2 + 200, h // 2 + 265), minimum=70)
    keys.key('ctrl-s')
    desktop.expect((212, 62, 183), panel=True, minimum=300)
    if not desktop.extended and desktop.serial.read_bytes().count(b'Widget initialized') != 1:
        raise RuntimeError('widget did not initialize exactly once on Apply')
    desktop.button('left')
    desktop.expect((62, 212, 183), panel=True, minimum=300)
    keys.key('meta_l-shift-e')
    tools()
    desktop.move_to(w // 2, 18)
    desktop.button('right')
    time.sleep(.3)
    desktop.move_to(w // 2 - 310, h // 2 + 287)
    desktop.button('left')
    time.sleep(.25)
    record('restored')
    # Compile the shipped task list with real Quickshell imports and output
    # bindings. Undo the local copy so this fixture can also test defaults.
    desktop.move_to(250, 18)
    desktop.button('right')
    record('tasks-source')
    keys.key('ctrl-s')
    time.sleep(.45)
    record('tasks-applied')
    tools()
    keys.key('ctrl-z')
    time.sleep(.2)
    # Opt a clock into the separate renderer, then undo it.
    desktop.move_to(w // 2, 18)
    desktop.button('right')
    time.sleep(.35)
    desktop.move_to(w // 2 - 380, h // 2 + 189)
    desktop.button('left')
    record('separate')
    keys.key('ctrl-s')
    time.sleep(.8)
    record('separate-applied')
    tools()
    keys.key('ctrl-z')
    time.sleep(.25)
    keys.key('ctrl-s')
    tools(False)
    desktop.expect((62, 212, 183), panel=True, minimum=300, visible=False)
    desktop.expect((212, 62, 183), panel=True, minimum=300, visible=False)
    # Reopen without a selected widget so additions target the end zone.
    keys.key('meta_l-shift-e')
    tools()
    keys.key('ctrl-f')
    record('palette')
    keys.type_text('clock\n')
    record('widget')
    keys.key('ctrl-z')
    keys.key('ctrl-shift-z')
    keys.key('ctrl-s')
    tools(False)
    record('applied')
    keys.type_text('tvvt-shell --edit\n')
    tools()
    drag(w // 2, 48, 3, h // 2)
    record('vertical')
    keys.key('ctrl-z')
    time.sleep(.2)
    keys.key('ctrl-f')
    time.sleep(.2)
    keys.type_text('clock')
    time.sleep(.2)
    drag(w // 2 - 196, 336, w - 294, h // 2)
    record('desktop')
    keys.key('ctrl-s')
    tools(False)
    record('desktop-live')
    keys.type_text('tvvt-shell --edit\n')
    tools()
    keys.key('esc')
    tools(False)
    keys.type_text('cp -r /usr/share/tvvt-shell/widgets/counter ~/.local/share/tvvt-shell/widgets/\n')
    time.sleep(.4)
    keys.key('meta_l-shift-e')
    tools()
    keys.key('ctrl-f')
    time.sleep(.2)
    keys.type_text('counter\n')
    purple = (88, 70, 187)
    # While selected the editor tints the counter. Check its exact color after Done.
    record('installed')
    # Drive all four generated fields using actual pointer and keyboard
    # events. The persisted result is checked after leaving the desktop.
    desktop.move_to(w // 2 + 20, 236)
    desktop.button('left')
    desktop.move_to(w // 2 - 180, 311)
    desktop.button('left')
    keys.key('ctrl-a')
    keys.type_text('Tally')
    desktop.move_to(w // 2 - 209, 354)
    desktop.button('left')
    desktop.move_to(w // 2 - 242, 422)
    desktop.button('left')
    record('configured')
    keys.key('ctrl-s')
    tools(False)
    record('example')
    desktop.expect(purple, panel=True, minimum=1200)
    desktop.move_to(w - 75, 20)
    desktop.button('left')
    orange = (250, 134, 75)
    desktop.expect(orange, panel=True, minimum=1200)

    # An invalid program must leave the previous instance and its counter
    # alive. A successful edit replaces just that widget, with a fresh model.
    keys.type_text('f=~/.local/share/tvvt-shell/widgets/counter/main.qml; cp $f ~/good; echo bad > $f\n')
    time.sleep(.7)
    desktop.expect(orange, panel=True, minimum=600)
    record('broken')
    keys.type_text("sed 's/5846bb/28a578/g' ~/good > $f\n")
    green = (40, 165, 120)
    desktop.expect(green, panel=True, minimum=1200)
    record('reloaded')

    # Exercise file replacement, validation, edge reservation and a missing
    # optional package through the installed engine's real file watcher.
    draft = {'version': 1, 'panels': [
        {'id': 'test', 'edge': 'bottom', 'height': 48, 'length': 65,
         'color': '#3062a4', 'zones': {'center': [{'id': 'time', 'type': 'clock'}]}},
        {'id': 'rail', 'edge': 'left', 'height': 46, 'color': '#902769',
         'zones': {'start': [{'id': 'miss', 'type': 'uninstalled'},
                             {'id': 'read', 'type': 'ext.storage'}]}},
        {'id': 'hide', 'visibility': 'auto', 'color': '#a75b13', 'zones': {}},
        {'id': 'side', 'visibility': 'dodge', 'edge': 'right', 'color': '#774a41',
         'zones': {'center': [{'id': 'menu', 'type': 'session'}]}}
    ]}
    source = json.dumps(draft, separators=(',', ':'))
    keys.type_text("p=~/.config/tvvt-shell/layout.json; cp $p ~/saved; echo '" + source +
                   "' > ~/file; mv ~/file $p\n")
    desktop.expect((48, 98, 164), rows=(h-48, h), minimum=w*12)
    desktop.expect((144, 39, 105), minimum=h*16)
    record('panels')
    hidden, edge = (167, 91, 19), (119, 74, 65)
    desktop.expect(hidden, minimum=w*5, panel=True, visible=False)
    desktop.move_to(w // 2, 0)
    desktop.expect(hidden, minimum=w*5, panel=True)
    desktop.move_to(w // 2, h // 2)
    desktop.expect(hidden, minimum=w*5, panel=True, visible=False)
    desktop.expect(edge, minimum=h*10)
    keys.type_text('tvvt-desktop-probe --native-window &\n')
    desktop.expect((213, 64, 96))
    keys.key('meta_l-m')
    desktop.expect(edge, minimum=h*10, visible=False)
    record('dodge')
    keys.key('alt-f4')
    desktop.expect((213, 64, 96), visible=False)
    desktop.expect(edge, minimum=h*10)
    keys.type_text('echo invalid > $p\n')
    time.sleep(.25)
    desktop.expect((144, 39, 105), minimum=h*16)
    keys.type_text('mv ~/saved $p\n')
    desktop.expect(green, panel=True, minimum=1200)
    # Locking discards an unsaved edit. Removing every panel via an
    # external edit must also leave an independent way to open the editor.
    if not desktop.hotplug:
        keys.key('meta_l-shift-e')
        tools()
        keys.key('tab')
        keys.key('delete')
        before = desktop.serial.read_bytes().count(b'All native outputs ready')
        keys.key('meta_l-l')
        desktop.expect_protected()
        keys.type_text(desktop.password + '\n')
        desktop.await_resume(before)
        tools(False)
        desktop.expect(green, panel=True, minimum=1200)
    keys.type_text("cp $p ~/saved; echo '{\"version\":1,\"panels\":[]}' > $p\n")
    desktop.expect(green, panel=True, minimum=600, visible=False)
    keys.key('meta_l-shift-e')
    tools()
    keys.key('esc')
    tools(False)
    keys.type_text('mv ~/saved $p\n')
    desktop.expect(green, panel=True, minimum=1200)
    if desktop.extended:
        # Move the bar across real Wayland outputs while holding the implicit
        # pointer grab on the source. A lost editing output rolls back the
        # transaction, even when that output was added after login.
        name, offset = 1, w
        if desktop.hotplug:
            desktop.change_viewer(2, 800, 600, rb'Monitor .* logical=800x600')
            name, offset = 2, w + desktop.frame(secondary=1)[0]
        desktop.expect(green, panel=True, minimum=600, secondary=name)
        keys.key('meta_l-shift-e')
        tools()
        drag(w // 2, 48, offset + 4, 300)
        desktop.expect(panel, rows=(150, 550), secondary=name, minimum=23000)
        if desktop.hotplug:
            desktop.change_viewer(2, 0, 0, rb'Disconnected TUNIX-')
        else:
            keys.key('esc')
        tools(False)
        desktop.expect(green, panel=True, minimum=1200)
    log = desktop.serial.read_bytes()
    if log.count(b'Desktop panel launched pid=') != initial or b'Tunix/Shell/' in log:
        raise RuntimeError('editor restarted or issued QML diagnostics')
    print('PASS: TVVT panel editing, picker, keyboard, live apply and cancel')
