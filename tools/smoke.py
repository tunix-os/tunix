#!/usr/bin/env python3
"""Boot the actual raw disk in QEMU and require kernel serial output."""
import argparse
import os
import re
from pathlib import Path
import subprocess
import tempfile
import time

EXPECTED = b"tunix: interrupt and kthread bring-up complete"
SGR = re.compile(rb"\x1b\[[0-9;]*m")


LOCAL_QEMU = Path(__file__).resolve().parent.parent / "build/tools/qemu-build/qemu-system-x86_64"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default=str(LOCAL_QEMU))
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--memory", default="128M")
    parser.add_argument("--cpu", default="host,migratable=off")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="kvm")
    parser.add_argument("--cpu-pm", action="store_true", help="enable KVM native monitor waits (QEMU cpu-pm)")
    parser.add_argument("--cpus", type=int, default=1)
    parser.add_argument("--topology", help="QEMU -smp topology, e.g. 6,sockets=2,cores=3,threads=1")
    parser.add_argument("--machine", default="pc")
    parser.add_argument("--hpet-intcap", help="override QEMU HPET routing mask, e.g. 0x00f00000")
    parser.add_argument("--expect", default=EXPECTED.decode("ascii"))
    parser.add_argument("--expect-any", action="append", default=[], help="additional acceptable result, for optional backends")
    parser.add_argument("--require", action="append", default=[], help="require each additional serial marker at completion")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("timeout must be positive")
    if args.cpus < 1:
        parser.error("cpus must be positive")
    if args.cpu_pm and args.accel != "kvm":
        parser.error("--cpu-pm requires --accel kvm")

    # Each boot owns its serial log and QEMU snapshot overlay. Tests never
    # mutate the shared input image while different configurations boot it.
    with tempfile.TemporaryDirectory(prefix="tunix-smoke-") as work:
        serial = Path(work) / "serial.log"
        with (Path(work) / "qemu.log").open("w+b") as log:
            environment = os.environ.copy()
            environment["TMPDIR"] = work
            extra = ["-global", f"hpet.hpet-intcap={args.hpet_intcap}"] if args.hpet_intcap else []
            if args.cpu_pm:
                extra += ["-overcommit", "cpu-pm=on"]
            process = subprocess.Popen([
                args.qemu, "-machine", args.machine, "-accel", args.accel, "-m", args.memory,
                "-smp", args.topology or str(args.cpus),
                "-cpu", args.cpu,
                "-drive", f"file={args.disk.resolve()},format=raw,if=ide,index=0",
                "-boot", "c", "-display", "none", "-monitor", "none",
                "-serial", f"file:{serial}", "-nic", "none", "-snapshot",
                "-no-reboot", "-no-shutdown", *extra,
            ], stdout=log, stderr=log, env=environment)
            try:
                deadline = time.monotonic() + args.timeout
                output = b""
                while time.monotonic() < deadline:
                    output = serial.read_bytes() if serial.exists() else b""
                    # Match plain text while preserving ANSI colors in displayed logs.
                    # A styled prefix must not split an expected diagnostic marker.
                    plain_output = SGR.sub(b"", output)
                    if any(result.encode("ascii") in plain_output for result in [args.expect, *args.expect_any]):

                        # Boot success is distinct from feature-path coverage. A fallback boot
                        # cannot satisfy a requested common-TSC or native-monitor marker.
                        missing = [marker for marker in args.require if marker.encode("ascii") not in plain_output]
                        if missing:
                            raise SystemExit("Boot completed without required markers: " + repr(missing)
                                             + "\nSerial:\n" + output.decode(errors="replace"))
                        print(output.decode("ascii", errors="replace").strip())
                        print("PASS: raw disk boot produced expected serial result")
                        return
                    if process.poll() is not None:
                        break
                    time.sleep(0.1)
                log.seek(0)
                raise SystemExit("Boot failed or timed out.\n" + log.read().decode(errors="replace")
                                 + "\nSerial:\n" + output.decode(errors="replace"))

            # Always reap the child, including failed assertions and timeouts. A
            # stuck VM must not leak vCPU threads into later tests.
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == "__main__":
    main()
