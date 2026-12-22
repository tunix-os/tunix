#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Validate guest MWAITX residency/store wakes and sample KVM exits via QMP."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
QEMU = ROOT / "build/tools/qemu-build/qemu-system-x86_64"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disk", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=90)
    args = parser.parse_args()
    if args.cpus < 2 or args.timeout <= 0:
        parser.error("at least two CPUs and a positive timeout are required")
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "results.json").unlink(missing_ok=True)
    gates = []
    for accelerator, cpu in (("kvm", "host,migratable=off,mwaitx=on,enforce"),
                             ("tcg", "max,mwaitx=on,enforce")):
        result = subprocess.run(
            [str(QEMU), "-accel", accelerator, "-cpu", cpu,
             "-display", "none", "-nodefaults", "-S"],
            capture_output=True, text=True, timeout=10)
        gates.append({"accelerator": accelerator, "cpu": cpu,
                      "returncode": result.returncode, "stderr": result.stderr})
        if result.returncode == 0 or "mwaitx" not in result.stderr:
            raise RuntimeError(f"missing unsupported-MWAITX rejection: {gates[-1]}")
    (args.output / "gates.json").write_text(json.dumps(gates, indent=2) + "\n")
    with tempfile.TemporaryDirectory(prefix="tunix-mwaitx-") as temporary:
        work = Path(temporary)
        qmp = work / "qmp.sock"
        serial = args.output.resolve() / "serial.log"
        serial.write_text("")
        command = [str(QEMU), "-machine", "pc", "-accel", "kvm", "-m", "128M",
                   "-smp", str(args.cpus), "-cpu", "host,migratable=off,enforce",
                   "-overcommit", "cpu-pm=on", "-drive",
                   f"file={args.disk.resolve()},format=raw,if=ide,index=0",
                   "-display", "none", "-monitor", "none", "-nic", "none",
                   "-qmp", f"unix:{qmp},server=on,wait=off", "-serial", f"file:{serial}",
                   "-snapshot", "-no-reboot", "-no-shutdown"]
        environment = os.environ.copy()
        environment["TMPDIR"] = temporary
        with (args.output / "qemu.log").open("w") as log:
            process = subprocess.Popen(command, stdout=log, stderr=log, env=environment)
            connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            connection.settimeout(5)
            deadline = time.monotonic() + args.timeout
            try:
                while not qmp.exists():
                    if process.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError("QEMU failed to create QMP socket")
                    time.sleep(0.02)
                connection.connect(str(qmp))
                with connection.makefile("rwb") as stream:
                    json.loads(stream.readline())

                    def qcommand(name, arguments=None):
                        packet = {"execute": name}
                        if arguments is not None:
                            packet["arguments"] = arguments
                        stream.write(json.dumps(packet).encode() + b"\n")
                        stream.flush()
                        while True:
                            response = json.loads(stream.readline())
                            if "error" in response:
                                raise RuntimeError(response["error"])
                            if "return" in response:
                                return response["return"]

                    qcommand("qmp_capabilities")
                    snapshots = {}
                    while time.monotonic() < deadline:
                        text = re.sub(r"\x1b\[[0-9;]*m", "", serial.read_text(errors="replace"))
                        if "FAILED" in text or "[panic]" in text:
                            raise RuntimeError("guest failed; see serial.log")
                        for phase in ("begin", "end"):
                            if f"wait-test: exit burst {phase}" in text and phase not in snapshots:
                                if phase == "begin" and "wait-test: exit burst end" in text:
                                    raise RuntimeError("missed the exit sampling interval")
                                snapshots[phase] = qcommand("query-stats", {
                                    "target": "vcpu", "providers": [{"provider": "kvm"}]})
                        if "keytest: ready>" in text:
                            break
                        if process.poll() is not None:
                            raise RuntimeError("QEMU exited prematurely")
                        time.sleep(0.01)
                    else:
                        raise RuntimeError("guest timed out")
                    if "userspace: MWAITX instruction tests passed" not in text:
                        raise RuntimeError("MWAITX was not qualified/executed")
                    if snapshots.keys() != {"begin", "end"}:
                        raise RuntimeError("missing KVM counter snapshots")

                    def counters(rows):
                        totals = {}
                        for row in rows:
                            for stat in row["stats"]:
                                if isinstance(stat["value"], int):
                                    totals[stat["name"]] = totals.get(stat["name"], 0) + stat["value"]
                        return totals

                    before, after = (counters(snapshots[p]) for p in ("begin", "end"))
                    delta = {key: value - before[key] for key, value in after.items()}
                    timers = {int(budget): int(ticks) for budget, ticks in re.findall(
                        r"wait-test timer budget=(\d+) median_ticks=(\d+)", text)}
                    store = re.search(r"wait-test store samples=(\d+) median_ticks=(\d+)", text)
                    prechanged = re.search(r"wait-test prechanged median_ticks=(\d+)", text)
                    # These thresholds qualify this hardware experiment, not POSIX
                    # correctness: spurious/interrupt returns remain legal.
                    effective = (len(timers) == 3 and
                                 timers[262144] > timers[4096] * 4 and
                                 timers[262144] > 131072 and store is not None and
                                 int(store[1]) >= 32 and int(store[2]) < timers[262144] * 0.8 and
                                 prechanged is not None and
                                 int(prechanged[1]) < timers[262144] / 4)
                    native = "exits" in delta and 0 <= delta["exits"] < 100000
                    result = {"effective_wait": effective, "native_exit_rate": native,
                              "timer_median_ticks": timers,
                              "store_samples": int(store[1]) if store else 0,
                              "store_median_ticks": int(store[2]) if store else None,
                              "kvm_delta": delta, "kvm_snapshots": snapshots,
                              "iterations": 1000000, "command": command,
                              "gates": gates,
                              "host": platform.platform(),
                              "qemu_sha256": hashlib.sha256(QEMU.read_bytes()).hexdigest()}
                    (args.output / "results.json").write_text(json.dumps(result, indent=2) + "\n")
                    print(json.dumps({k: result[k] for k in (
                        "effective_wait", "native_exit_rate", "timer_median_ticks",
                        "store_samples", "store_median_ticks", "kvm_delta")}, indent=2))
                    if not effective or not native:
                        raise RuntimeError("hardware qualification inconclusive/failed; see results.json")
            finally:
                connection.close()
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == "__main__":
    main()
