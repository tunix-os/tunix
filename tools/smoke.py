#!/usr/bin/env python3
"""Boot the actual raw disk in QEMU and require kernel serial output."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time

EXPECTED = b"Hello world from tunix (x86_64 kernel)!"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=15)
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("timeout must be positive")
    with tempfile.TemporaryDirectory(prefix="tunix-smoke-") as work:
        serial = Path(work) / "serial.log"
        with (Path(work) / "qemu.log").open("w+b") as log:
            environment = os.environ.copy()
            environment["TMPDIR"] = work
            process = subprocess.Popen([
                args.qemu, "-machine", "pc", "-accel", "tcg", "-m", "128M",
                "-drive", f"file={args.disk.resolve()},format=raw,if=ide,index=0",
                "-boot", "c", "-display", "none", "-monitor", "none",
                "-serial", f"file:{serial}", "-nic", "none", "-snapshot",
                "-no-reboot", "-no-shutdown",
            ], stdout=log, stderr=log, env=environment)
            try:
                deadline = time.monotonic() + args.timeout
                output = b""
                while time.monotonic() < deadline:
                    output = serial.read_bytes() if serial.exists() else b""
                    if EXPECTED in output:
                        print(output.decode("ascii", errors="replace").strip())
                        print("PASS: BIOS -> GRUB raw sectors -> Multiboot2 -> 64-bit C++ kernel")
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
