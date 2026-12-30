# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""End-to-end seat, Settings and recording decisions using synthetic silence."""

import time
from desktop_apps_fixture import capture, marker


def exercise(d):
    def check(command, index):
        d.keyboard.type_text(command + "; " + marker(index) + "\n")
        d.expect((18, 201, index), minimum=80)

    def prompt(accept):
        width, height, _ = d.frame()
        y = (height - 92) // 4
        region = dict(minimum=width, rows=(y, y + 3))
        d.expect((104, 220, 236), **region)
        time.sleep(0.12)
        capture(d, "consent")
        if accept is None:
            # Expiry dismisses the prompt without keyboard input. Leave it
            # alone until near the real deadline before sampling more frames.
            time.sleep(26)
        else:
            d.keyboard.key("alt-y" if accept else "esc")
        d.expect((104, 220, 236), visible=False, **region)

    check("audioctl > ~/.apps; pactl info >> ~/.apps; pw-link -i >> ~/.apps", 51)
    # Orbit places the speaker immediately left of the network control.
    # Read back via the native mixer, independently of the slider preview.
    width, _, _ = d.frame()
    d.move_to(width - 154, 20)
    d.button("left")
    d.expect(d.panels["quickshell"][1], rows=(60, 170), minimum=14000)
    d.move_to(width - 200, 150)
    d.button("left")
    time.sleep(0.3)
    capture(d, "slider")
    d.keyboard.key("esc")
    check("audioctl >> ~/.apps", 60)
    d.move_to(width - 154, 20)
    d.button("left")
    d.expect(d.panels["quickshell"][1], rows=(60, 170), minimum=14000)
    d.move_to(width - 100, 150)
    d.button("left")
    d.keyboard.key("end")
    time.sleep(0.25)
    d.keyboard.key("esc")
    d.keyboard.type_text("tvvt-settings --page sound 2>> ~/.apps\n")
    time.sleep(1)
    capture(d, "settings")
    for key in ["volumedown", "volumedown", "volumeup", "audiomute"]:
        d.keyboard.key(key)
        time.sleep(0.09)
    time.sleep(0.45)
    capture(d, "changed")
    d.keyboard.key("alt-f4")
    time.sleep(0.3)
    # Churn and close seat-epoch leases before logout. Reclamation must
    # remove each connection from both the image and the live seat list.
    check(
        "for i in 1 2 3 4 5 6 7 8; do audioctl -i stats >/dev/null; done; audioctl >> ~/.apps", 52
    )
    d.keyboard.type_text("audiorecord expired.wav 2>> ~/.apps\n")
    prompt(None)
    check("test ! -e expired.wav && echo expired >> ~/.apps", 59)
    # An unattended request must not block any later review on this seat.
    d.keyboard.type_text("audiorecord deny.wav 2>> ~/.apps\n")
    prompt(False)
    check("test ! -e deny.wav && echo denied >> ~/.apps", 53)
    d.keyboard.type_text("audiorecord -t 18 sample.wav 2>> ~/.apps &\n")
    prompt(True)
    time.sleep(0.6)
    capture(d, "recording")
    check("audioctl -i stats >> ~/.apps; audioctl revoke", 54)
    check(
        "wait; audioctl -i stats >> ~/.apps; wc -c sample.wav >> ~/.apps; od -An -tu4 -j40 -N4 sample.wav >> ~/.apps",
        55,
    )

    # An active grant expires with the physical seat, including a lock
    # while the client, its shell and the compositor all survive.
    d.keyboard.type_text("audiorecord -t 30 locked.wav 2>> ~/.apps &\n")
    prompt(True)
    time.sleep(0.5)
    check("audioctl -i stats >> ~/.apps", 56)
    previous = d.serial.read_bytes().count(b"All native outputs ready")
    d.keyboard.key("meta_l-l")
    d.expect_protected()
    d.keyboard.type_text(d.password + "\n")
    d.await_resume(previous)
    d.expect((18, 201, 56), minimum=80)
    check("wait; wc -c locked.wav >> ~/.apps; audioctl -i stats >> ~/.apps", 57)
    # A fresh request needs another decision from the reconnected reviewer.
    d.keyboard.type_text("audiorecord denied-again.wav 2>> ~/.apps\n")
    prompt(False)
    check("test ! -e denied-again.wav && echo reapproved-only >> ~/.apps", 58)


def collect(report):
    import re

    if (
        "Server Name: PulseAudio (on PipeWire" not in report
        or "tunix.output:playback_FL" not in report
    ):
        raise RuntimeError(
            "Graphical session did not start its private compatibility graph: " + report
        )
    sizes = re.search(r"(\d+) sample\.wav\s+(\d+)", report)
    if not sizes or int(sizes[1]) != int(sizes[2]) + 44:
        raise RuntimeError("Revoked capture did not finalize its WAVE header: " + report)
    locked = re.search(r"(\d+) locked\.wav", report)
    if (
        not locked
        or not 44 < int(locked[1]) < 30 * 48000 * 4
        or "reapproved-only" not in report.splitlines()
        or report.count("audio: streams=1") < 2
        or report.count("audio: streams=0") < 2
    ):
        raise RuntimeError("Capture did not end on lock or review did not reconnect: " + report)
    if not (
        re.search(r"output\* .*volume=(4[0-9]|5[0-9])%", report)
        and re.search(r"output\* .*volume=95% muted", report)
        and "Protocol error" not in report
        and "expired" in report.splitlines()
        and "denied" in report.splitlines()
        and "audio: streams=1" in report
        and "audio: streams=0" in report
        and re.search(r"\d{5,} sample.wav", report)
    ):
        raise RuntimeError("Audio seat did not complete volume, consent and revoke: " + report)
    print("Audio seat: gain, mute, denial, recording, revoke and session lock passed")
