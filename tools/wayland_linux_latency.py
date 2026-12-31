# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run the Linux/Weston reference with the Tunix benchmark's RFB observer."""
import argparse
import json
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from interactive_fixture import configure_topology
from qemu_affinity import Qmp, host_topology, pin_helpers, pin_vcpus, validate_pins, verify_affinity
from qemu_platform import gpu_device_suffix, native_wait_args, native_wait_profile
from wayland_latency import observe, renderer_environment, renderer_helpers


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("initrd", type=Path)
    parser.add_argument("results", type=Path)
    parser.add_argument("--uefi", nargs=2, type=Path, metavar=("CODE", "VARS"),
                        help="boot through OVMF with a disposable variable store")
    parser.add_argument("--vendor", choices=("amd", "intel"), default="amd")
    parser.add_argument("--pins", default="1,2")
    parser.add_argument("--match-topology", action="store_true",
                        help="expose the LLC/core/SMT shape of the pinned CPUs to the guest")
    parser.add_argument("--helpers", default="0,8,16,24")
    parser.add_argument("--load", choices=("idle", "cpu", "io", "gpu", "render"))
    parser.add_argument("--xwayland", action="store_true",
                        help="run the X11 and Wayland pair with the Xwayland initrd")
    parser.add_argument("--samples", type=int)
    parser.add_argument("--keys", choices=("paced", "burst"))
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()
    if args.samples is None:
        args.samples = 160 if args.xwayland else 1000
    pins, helpers = [list(map(int, value.split(","))) for value in (args.pins, args.helpers)]
    if args.xwayland and (args.load or args.keys):
        parser.error("Xwayland comparison runs its own workloads")
    if not 1 <= args.samples <= 2**32 - 66 or (not args.load and not args.xwayland and args.samples != 1000):
        parser.error("a variable sample count requires a W9 load case or Xwayland comparison")
    if args.keys and not args.load:
        parser.error("key latency requires an explicit load case")
    workers = len(pins) if args.load in ("cpu", "render") else int(args.load in ("io", "gpu"))
    helpers = renderer_helpers(pins, helpers)
    validate_pins(pins, helpers, host_topology())
    args.results.mkdir(parents=True, exist_ok=True)
    serial = args.results / "linux.serial"
    with tempfile.TemporaryDirectory() as tmp:
        qmp, rfb = Path(tmp) / "qmp", Path(tmp) / "rfb"
        boot_args = "console=ttyS0 rdinit=/init"
        if args.load:
            boot_args += f" w9.load={args.load} w9.samples={args.samples} w9.workers={workers}"
        if args.keys:
            boot_args += " i8042.direct w9.keys=1"
        if args.xwayland:
            boot_args += f" xw.samples={args.samples}"
        cmd = [*renderer_environment(), "taskset", "-c", ",".join(map(str, helpers)), "build/tools/qemu-build/qemu-system-x86_64",
               "-machine", "q35,kernel-irqchip=split", "-accel", "kvm",
               *native_wait_args("host,migratable=off", native_wait_profile()),
               "-smp", str(len(pins)), "-m", "8192", "-vga", "none", "-nic", "none",
               "-device", "pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1",
               "-device", "virtio-vga-gl,bus=gpurp,iommu_platform=on,xres=1920,yres=1080"
               + gpu_device_suffix("virtio-vga-gl"),
               "-device", ("amd-iommu,intremap=on,dma-remap=on,xtsup=on,device-iotlb=off"
                           if args.vendor == "amd" else "intel-iommu,intremap=on,device-iotlb=off"),
               "-display", "egl-headless", "-vnc", f"unix:{rfb}", "-serial", f"file:{serial}",
               "-kernel", str(args.kernel), "-initrd", str(args.initrd),
               "-append", boot_args, "-no-reboot",
               "-qmp", f"unix:{qmp},server=on,wait=off", "-S"]
        if args.uefi:
            code, variables = args.uefi
            cmd += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={code}",
                    "-drive", f"if=pflash,format=raw,unit=1,snapshot=on,file={variables}"]
        if args.match_topology:
            configure_topology(cmd, pins)
        if args.load == "io":
            disk = Path(tmp) / "writeback.ext2"
            with disk.open("wb") as image:
                image.truncate(128 * 1024 * 1024)
            subprocess.run(["mkfs.ext2", "-qF", str(disk)], check=True)
            cmd += ["-device", "pcie-root-port,id=storage,bus=pcie.0,addr=5,chassis=5",
                    "-device", "ich9-ahci,id=ahci,bus=storage,addr=0",
                    "-drive", f"file={disk},format=raw,if=none,id=ext2,cache=writeback",
                    "-device", "ide-hd,drive=ext2,bus=ahci.0,logical_block_size=512,physical_block_size=4096"]
        serial.unlink(missing_ok=True)
        (args.results / "command.json").write_text(json.dumps(cmd, indent=2))
        process = subprocess.Popen(cmd)
        try:
            monitor = Qmp(qmp, process)
            placement = pin_vcpus(monitor, process, pins, helpers, place_render_helpers=True)
            monitor.command("cont")

            def wait_for(marker, timeout):
                deadline = time.monotonic() + timeout
                while not serial.exists() or marker not in serial.read_bytes():
                    if process.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f"Missing {marker!r} from Linux client, see {serial}")
                    time.sleep(.1)

            ready = b"Key latency ready" if args.keys else b"Wayland latency ready"
            wait_for(b"XW_BENCH_READY" if args.xwayland else ready, 25)
            boot = serial.read_text(errors="replace")
            if not re.search(r"1920x1080@60\.0[^\n]*current", boot) or "GL renderer: virgl" not in boot:
                raise RuntimeError("Weston did not select 1080p60 with VirGL")

            def placed():
                placement["warmup_moves"] = pin_helpers(process, placement)
                placement["measurement_start"] = verify_affinity(process, placement)

            if args.xwayland:
                from xwayland_fixture import collect_x11_benchmark, measure_keys

                # PID 1 runs the pair consecutively, without a desktop shell
                # prompt. Each final, unmeasured key retires one probe.
                def start(name, _command):
                    wait_for(b"XW_KEYS" if name == "x11" else ready, 90)

                def retire(_name):
                    monitor.command("send-key", {"keys": [{"type": "qcode", "data": "a"}]})

                placed()
                measure_keys(args.results, rfb, args.samples, start, retire)
                collect_x11_benchmark(serial.read_text(errors="replace").replace("\r", ""), args.results)
            elif args.keys:
                from wayland_key_latency import inject
                placed()
                order = inject(monitor, args.samples, args.keys, args.seed)
            else:
                with socket.socket(socket.AF_UNIX) as connection:
                    connection.settimeout(5)
                    connection.connect(str(rfb))
                    with (args.results / "linux.jsonl").open("w") as stream:
                        observe(connection, 940, 520, args.samples, 1, stream, after_warmup=placed)
            placement["after"] = verify_affinity(process, placement)
            (args.results / "affinity.json").write_text(json.dumps(placement, indent=2))
            # One final, unmeasured key asks the probe to exit. PID 1 then
            # powers down this disposable Linux initramfs.
            if not args.keys and not args.xwayland:
                monitor.command("send-key", {"keys": [{"type": "qcode", "data": "a"}]})
            monitor.close()
            if process.wait(timeout=45 if args.keys else 10) or b"W4_CLIENT_EXIT_OK" not in serial.read_bytes():
                raise RuntimeError("Linux reference failed to finish the client and power off")
            if args.keys:
                from wayland_key_latency import collect_linux
                collect_linux(serial.read_text(errors="replace").replace("\r", ""),
                              args.results, args.load, len(pins), order)
            elif args.load:
                from wayland_w9 import work_rows
                report = work_rows(serial.read_text(errors="replace").replace("\r", ""),
                                   f"gui-{args.load}", workers)
                (args.results / "w9-work.json").write_text(json.dumps(report, indent=2) + "\n")
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait()


if __name__ == "__main__":
    main()
