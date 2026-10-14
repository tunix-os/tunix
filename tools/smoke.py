#!/usr/bin/env python3
"""Boot the actual raw disk in QEMU and require kernel serial output."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time

EXPECTED = b"tunix: interrupt and kthread bring-up complete"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--memory", default="128M")
    parser.add_argument("--cpu", default="Skylake-Client")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--cpus", type=int, default=1)
    parser.add_argument("--topology", help="QEMU -smp topology, e.g. 6,sockets=2,cores=3,threads=1")
    parser.add_argument("--machine", default="pc")
    parser.add_argument("--hpet-intcap", help="override QEMU HPET routing mask, e.g. 0x00f00000")
    parser.add_argument("--expect", default=EXPECTED.decode("ascii"))
    parser.add_argument("--expect-any", action="append", default=[], help="additional acceptable result, for optional backends")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("timeout must be positive")
    if args.cpus < 1:
        parser.error("cpus must be positive")
    with tempfile.TemporaryDirectory(prefix="tunix-smoke-") as work:
        serial = Path(work) / "serial.log"
        with (Path(work) / "qemu.log").open("w+b") as log:
            environment = os.environ.copy()
            environment["TMPDIR"] = work
            extra = ["-global", f"hpet.hpet-intcap={args.hpet_intcap}"] if args.hpet_intcap else []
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
                    if any(result.encode("ascii") in output for result in [args.expect, *args.expect_any]):
                        print(output.decode("ascii", errors="replace").strip())
                        print("PASS: raw disk boot produced expected serial result")
                        return
                    if process.poll() is not None:
                        break
                    time.sleep(0.1)
                log.seek(0)
                raise SystemExit("Boot failed or timed out.\n" + log.read().decode(errors="replace")
                                 + "\nSerial:\n" + output.decode(errors="replace"))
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
