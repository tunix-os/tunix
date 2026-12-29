# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Measure individual keyboard and panel actions on a private QEMU RFB frontend."""
import argparse
from contextlib import contextmanager
import json
import os
import random
import re
import socket
import struct
import sys
import time


def renderer_environment():
    env = ['env', 'GALLIUM_THREAD=0', 'mesa_glthread=false']
    if guard := os.getenv('TUNIX_TEST_MESA_AFFINITY_GUARD'):
        # Limit the interposer to the host QEMU process, outside either guest.
        existing = os.getenv('LD_PRELOAD')
        env.append(f'LD_PRELOAD={guard}:{existing}' if existing else f'LD_PRELOAD={guard}')
    return env


def renderer_helpers(pins, fallback):
    """Give LLC-chasing Mesa workers a whole cache domain apart from the vCPUs."""
    from qemu_affinity import host_topology
    rows = host_topology()
    available = {row['cpu'] for row in rows}
    for row in rows:
        group = set(row['llc_cpus'])
        if group <= available and group.isdisjoint(pins):
            return sorted(group)
    if set(fallback) <= available:
        return fallback
    busy = {cpu for row in rows if row["cpu"] in pins for cpu in row["siblings"]}
    return sorted(available - busy)


class Rfb:
    """Read raw rectangular damage from the private QEMU frontend."""

    def __init__(self, sock):
        self.sock = sock
        self.stream = sock.makefile("rb")
        if self.receive(12) != b"RFB 003.008\n":
            raise ValueError("expected QEMU RFB 3.8")
        sock.sendall(b"RFB 003.008\n")
        if 1 not in self.receive(self.receive(1)[0]):
            raise ValueError("fixture requires a private local RFB socket without authentication")
        self.send("B", 1)
        if self.receive(4) != bytes(4):
            raise ValueError("RFB setup failed")
        self.send("B", 1)
        self.width, self.height = struct.unpack("!HH", self.receive(4))
        self.receive(16)
        self.receive(int.from_bytes(self.receive(4), "big"))
        self.send("B3xBBBBHHHBBB3x", 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
        self.send("BBHi", 2, 0, 1, 0)  # raw pixel encoding

    def receive(self, count):
        data = self.stream.read(count)
        if len(data) != count:
            raise EOFError("QEMU closed the RFB stream")
        return data

    def send(self, fmt, *args):
        self.sock.sendall(struct.pack("!" + fmt, *args))

    def update(self, box, pixels, *, incremental):
        x, y, width, height = box
        if x < 0 or y < 0 or x + width > self.width or y + height > self.height:
            raise ValueError("sample box outside guest display")
        self.send("BBHHHH", 3, incremental, x, y, width, height)
        kind, count = struct.unpack("!BxH", self.receive(4))
        if kind != 0:
            raise ValueError(f"unexpected RFB response {kind}")
        changed = False
        for _ in range(count):
            left, top, w, h, encoding = struct.unpack("!HHHHi", self.receive(12))
            if encoding or left + w > self.width or top + h > self.height:
                raise ValueError("invalid raw rectangle")
            data = self.receive(w * h * 4)
            start, end = max(left, x), min(left + w, x + width)
            if start >= end:
                continue
            for row in range(max(top, y), min(top + h, y + height)):
                source = ((row - top) * w + start - left) * 4
                dest = ((row - y) * width + start - x) * 4
                length = (end - start) * 4
                pixels[dest:dest + length] = data[source:source + length]
                changed = True
        return changed

    def close(self):
        self.stream.close()


@contextmanager
def damage_region(socket_path, box):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(socket_path))
        rfb = Rfb(connection)
        pixels = bytearray(box[2] * box[3] * 4)
        rfb.update(box, pixels, incremental=False)

        def until_difference(reference, minimum, *, restore=False):
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                rfb.update(box, pixels, incremental=True)
                distance = sum(a != b for a, b in zip(reference, pixels, strict=True))
                if (distance < minimum if restore else distance >= minimum):
                    return time.monotonic_ns()
            raise RuntimeError('RFB region did not reach the expected pixel change')

        try:
            yield pixels, until_difference, lambda: rfb.update(box, pixels, incremental=False)
        finally:
            rfb.close()


def locate_patch(rfb):
    """Find a pre-painted client at its window manager's chosen position."""
    pixels = bytearray(rfb.width * rfb.height * 4)
    # XRGB and ARGB surfaces may have different padding bytes.
    padding = bytes(rfb.width * rfb.height)
    until = time.monotonic() + 10
    while time.monotonic() < until:
        rfb.update((0, 0, rfb.width, rfb.height), pixels, incremental=False)
        pixels[3::4] = padding
        at = pixels.find(bytes((128, 32, 64, 0)) * 32)
        if at >= 0 and at % 4 == 0:
            return at // 4 % rfb.width + 15, at // 4 // rfb.width
        time.sleep(.05)
    raise RuntimeError("latency client never painted its sample patch")


def observe(sock, x, y, samples, seed, output, before_tail=None, after_warmup=None,
            begin_batch=None, end_batch=None):
    rfb = Rfb(sock)
    if x is None and y is None:
        x, y = locate_patch(rfb)
    pixel = bytearray(4)

    def update(incremental):
        if rfb.update((x, y, 1, 1), pixel, incremental=incremental):
            return pixel[:3]
        return None

    if update(False) != bytes((128, 32, 64)):
        raise ValueError("coordinate must be inside the initial latency patch")
    # Forced refresh of unchanged pixels gives a same-frontend observation
    # control. Its cadence can differ from damage updates; never subtract it.
    controls = []
    for _ in range(32):
        start = time.monotonic_ns()
        if update(False) != bytes((128, 32, 64)):
            raise ValueError("patch changed during observer calibration")
        controls.append(time.monotonic_ns() - start)
    print(json.dumps(dict(refresh_control_ns=controls)), file=output, flush=True)
    rng = random.Random(seed)
    # Exercise a complete color cycle before placing any lazily created
    # shader workers and opening the measured interval.
    for ordinal in range(1, 64 + samples + 1):
        if begin_batch and (ordinal - 1) % 8 == 0:
            begin_batch()
        sequence = ordinal - 64
        if sequence == 1 and after_warmup:
            after_warmup()
        if before_tail and sequence == samples - 31:
            before_tail()
        time.sleep(rng.uniform(0.01, 0.04))
        start = time.monotonic_ns()
        rfb.send("BB2xI", 4, 1, ord("a"))
        if begin_batch:
            time.sleep(.001)  # Keep PS/2 make and break in separate IRQ batches.
        rfb.send("BB2xI", 4, 0, ord("a"))
        expected = bytes((128, 32, 64 + ordinal % 64))
        while update(True) != expected:
            if time.monotonic_ns() - start > 5_000_000_000:
                raise TimeoutError(f"missing event {sequence}")
        elapsed = time.monotonic_ns() - start
        if end_batch and (ordinal % 8 == 0 or sequence == samples):
            end_batch()
        if sequence <= 0:
            continue
        print(json.dumps(dict(sequence=sequence, rfb_ns=elapsed)), file=output, flush=True)
    rfb.close()


def observe_taskbar(path, point, x, y, samples):
    """Toggle the same client via real USB input while its load workers run.

    An RFB client stays open over warmup and measurement. The fixed pointer
    position produces button changes without relative travel. Verify both
    pixel states on every cycle, in order, before issuing another action.
    """
    rng = random.Random(1)
    box, pixel = (x, y, 1, 1), bytearray(4)
    # observe() has completed 64 warmup and 'samples' keyboard transitions.
    shown = bytes((128, 32, 64 + samples % 64))
    hidden = None
    events = []
    hold = 0.005
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(path))
        rfb = Rfb(connection)
        try:
            rfb.update(box, pixel, incremental=False)
            if pixel[:3] != shown:
                raise ValueError("client changed before the panel test")
            warmup = 8
            for cycle in range(1 - warmup, samples + 1):
                for action in ('minimize', 'restore'):
                    time.sleep(rng.uniform(.025, .065))
                    start = time.monotonic_ns()
                    rfb.send("BBHH", 5, 1, *point)
                    time.sleep(hold)
                    release = time.monotonic_ns()
                    rfb.send("BBHH", 5, 0, *point)
                    while True:
                        changed = rfb.update(box, pixel, incremental=True)
                        observed = time.monotonic_ns()
                        if observed - start > 5_000_000_000:
                            raise TimeoutError(f"taskbar {action} timed out on cycle {cycle}")
                        if not changed:
                            continue
                        if hidden is None and pixel[:3] != shown:
                            hidden = bytes(pixel[:3])
                        if pixel[:3] == (hidden if action == 'minimize' else shown):
                            break
                    if cycle > 0:
                        events.append(dict(cycle=cycle, action=action, rfb_ns=observed - start,
                                           hold_ns=release - start))
        finally:
            rfb.close()
    return dict(position=point, warmup=warmup, hold_ns=round(hold * 1e9), events=events)


def measure_tunix(args, process, affinity, work, qmp, qtest, *, x=16, y=16,
                  case='latency', samples=1000, task=None):
    from qemu_affinity import pin_helpers, verify_affinity
    def placed():
        affinity["renderer_warmup_moves"] = pin_helpers(process, affinity)
        affinity["measurement_start"] = verify_affinity(process, affinity)

    if args.wayland_latency_trace or args.tvvt_game is not None:
        import interactive_fixture as interactive
        kernel = args.disk.parent.parent / "kernel/tunix.elf"
        cursors = []

        def mark_tail():
            cursors.extend(interactive.key_cursors(qtest, kernel, args.build_cpus))

    raw = []
    if args.tvvt_game is not None:
        pages = interactive.profile_pages(qtest, kernel, args.build_cpus)

        def before_batch():
            cursors[:] = interactive.key_cursors(qtest, kernel, args.build_cpus)

        def after_batch():
            # A visible press can precede completion of its release interrupt.
            time.sleep(.006)
            for _ in range(4):
                before = interactive.key_cursors(qtest, kernel, args.build_cpus)
                trace = interactive.input_trace(interactive.read_profile_rows(qtest, pages))
                if before == interactive.key_cursors(qtest, kernel, args.build_cpus):
                    rows = interactive.input_events(cursors, trace)
                    events = [(when, value - 1) for value, when, _, _, phase, _ in rows if phase == 5]
                    raw.extend(sorted(events, key=lambda event: event[0]))
                    return
            raise RuntimeError("game IRQ capture did not settle")

    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(work / 'graphics.sock'))
        with (args.output / f'{case}.jsonl').open('w') as output:
            observe(connection, x, y, samples, 1, output,
                    mark_tail if args.wayland_latency_trace else None, placed,
                    before_batch if args.tvvt_game is not None else None,
                    after_batch if args.tvvt_game is not None else None)
    if args.tvvt_game is not None:
        from wayland_key_latency import ORIGIN, decode_bytes
        scan_set, edges = decode_bytes(raw, ['a'] * (samples + 64))
        (args.output / f'{case}-irq.json').write_text(json.dumps(dict(origin=ORIGIN, scan_set=scan_set, edges=edges)))
    if args.wayland_latency_trace:
        trace = interactive.snapshot(qmp, qtest, kernel, args.build_cpus)
        chains = sorted(interactive.input_chains(cursors, trace["interactive_trace"], 3),
                        key=lambda row: row["sequence"])
        if len(chains) != 32:
            raise RuntimeError("missing input report in 32-key trace tail")
        (args.output / "input-tail.json").write_text(json.dumps(chains))
    if task is not None:
        # Keep the original keyboard interval intact. The client waits for a
        # final key before retiring its surface and CPU workers.
        result = observe_taskbar(work / 'graphics.sock', task(), x, y, samples)
        (args.output / f'{case}-taskbar.json').write_text(json.dumps(result, indent=2))
    affinity["measurement_end"] = verify_affinity(process, affinity)
    (args.output / f'{case}-affinity.json').write_text(json.dumps(affinity, indent=2))


def collect_guest_frames(text, output):
    rows = re.findall(r'^FRAME (.*)$', text, re.MULTILINE)
    samples = [list(map(int, row.split())) for row in rows]
    if [row[0] for row in samples] != list(range(1, 1065)):
        raise RuntimeError("incomplete compositor latency trace")
    clients = [list(map(int, row.split())) for row in re.findall(
        r'^CLIENT (.*)$', text, re.MULTILINE)]
    if [row[0] for row in clients] != list(range(1, 1065)):
        raise RuntimeError("incomplete Wayland client trace")
    (output / "guest-frames.json").write_text(json.dumps(
        dict(compositor=samples[64:], client=clients[64:])))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("x", type=int)
    parser.add_argument("y", type=int)
    parser.add_argument("--samples", type=int, default=1000)
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(args.socket)
        observe(connection, args.x, args.y, args.samples, args.seed, sys.stdout)
