"""Run the W4 Linux reference with the same RFB observer as the Tunix guest."""
import argparse
import json
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from qemu_affinity import Qmp, host_topology, pin_helpers, pin_vcpus, validate_pins, verify_affinity
from qemu_platform import native_wait_args, native_wait_profile
from wayland_latency import observe, renderer_helpers


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("initrd", type=Path)
    parser.add_argument("results", type=Path)
    parser.add_argument("--vendor", choices=("amd", "intel"), default="amd")
    parser.add_argument("--pins", default="1,2")
    parser.add_argument("--helpers", default="0,8,16,24")
    args = parser.parse_args()
    pins, helpers = [list(map(int, value.split(","))) for value in (args.pins, args.helpers)]
    helpers = renderer_helpers(pins, helpers)
    validate_pins(pins, helpers, host_topology())
    args.results.mkdir(parents=True, exist_ok=True)
    serial = args.results / "linux.serial"
    with tempfile.TemporaryDirectory() as tmp:
        qmp, rfb = Path(tmp) / "qmp", Path(tmp) / "rfb"
        cmd = ["env", "GALLIUM_THREAD=0", "mesa_glthread=false", "taskset", "-c", ",".join(map(str, helpers)), "build/tools/qemu-build/qemu-system-x86_64",
               "-machine", "q35,kernel-irqchip=split", "-accel", "kvm",
               *native_wait_args("host,migratable=off", native_wait_profile()),
               "-smp", str(len(pins)), "-m", "8192", "-vga", "none", "-nic", "none",
               "-device", "pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1",
               "-device", "virtio-vga-gl,bus=gpurp,iommu_platform=on,xres=1920,yres=1080",
               "-device", ("amd-iommu,intremap=on,dma-remap=on,xtsup=on,device-iotlb=off"
                           if args.vendor == "amd" else "intel-iommu,intremap=on,device-iotlb=off"),
               "-display", "egl-headless", "-vnc", f"unix:{rfb}", "-serial", f"file:{serial}",
               "-kernel", str(args.kernel), "-initrd", str(args.initrd),
               "-append", "console=ttyS0 rdinit=/init", "-no-reboot",
               "-qmp", f"unix:{qmp},server=on,wait=off", "-S"]
        serial.unlink(missing_ok=True)
        (args.results / "command.json").write_text(json.dumps(cmd, indent=2))
        process = subprocess.Popen(cmd)
        try:
            monitor = Qmp(qmp, process)
            placement = pin_vcpus(monitor, process, pins, helpers, place_render_helpers=True)
            monitor.command("cont")
            deadline = time.monotonic() + 25
            while not serial.exists() or b"Wayland latency ready" not in serial.read_bytes():
                if process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"Linux client did not start; see {serial}")
                time.sleep(.1)
            boot = serial.read_text(errors="replace")
            if not re.search(r"1920x1080@60\.0[^\n]*current", boot) or "GL renderer: virgl" not in boot:
                raise RuntimeError("Weston did not select 1080p60 with VirGL")

            def placed():
                placement["warmup_moves"] = pin_helpers(process, placement)
                placement["measurement_start"] = verify_affinity(process, placement)

            with socket.socket(socket.AF_UNIX) as connection:
                connection.settimeout(5)
                connection.connect(str(rfb))
                with (args.results / "linux.jsonl").open("w") as stream:
                    observe(connection, 940, 520, 1000, 1, stream, after_warmup=placed)
            placement["after"] = verify_affinity(process, placement)
            (args.results / "affinity.json").write_text(json.dumps(placement, indent=2))
            # One final, unmeasured key asks the probe to exit. PID 1 then
            # powers down this disposable Linux initramfs.
            monitor.command("send-key", {"keys": [{"type": "qcode", "data": "a"}]})
            monitor.close()
            if process.wait(timeout=10) or b"W4_CLIENT_EXIT_OK" not in serial.read_bytes():
                raise RuntimeError("Linux reference failed to finish the client and power off")
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait()


if __name__ == "__main__":
    main()
