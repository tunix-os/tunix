#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Exercise the actual device, protected queues, mixer and client in a KVM guest."""

import argparse
import io
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time
import wave

import pci_group_fixture
from qemu_affinity import Qmp
from qemu_platform import iommu_flags, native_wait_args, native_wait_profile
import uefi


def check_pcm(path, expected_count=48000, copies=1, *, usb=False, gain=1):
    # QEMU 11's WAV backend can exit via QMP quit without calling
    # wav_fini_out(). Accept only its two unfinalized length fields. Never
    # pad or change a PCM byte, and still validate geometry and every frame.
    data = bytearray(path.read_bytes())
    if data[:16] == b"RIFF\0\0\0\0WAVEfmt " and data[36:44] == b"data\0\0\0\0":
        struct.pack_into("<I", data, 4, len(data) - 8)
        struct.pack_into("<I", data, 40, len(data) - 44)
        path.write_bytes(data)
    with wave.open(io.BytesIO(data), "rb") as source:
        if source.getparams()[:3] != (2, 2, 48000):
            raise ValueError(f"unexpected output geometry {source.getparams()}")
        pcm = source.readframes(source.getnframes())
    frames = list(struct.iter_unpack("<hh", pcm))
    print(f"host WAV frames={len(frames)}")
    if len(frames) < expected_count:
        raise ValueError("truncated output")
    # qemu's mixer can round toward zero by one unit on conversion to s16.
    # hw/usb/dev-audio.c selects 240/255 as its nominal feature-unit volume.
    # Check the device's specified gain. Never fit a gain to captured data.
    gain *= 240 / 255 if usb else 1
    for copy in range(copies):
        start = next(
            (
                i
                for i, (left, right) in enumerate(frames)
                if left < -2040 * gain and right > 2040 * gain
            ),
            None,
        )
        if start is None or start + expected_count > len(frames):
            raise ValueError(f"missing diagnostic output {copy + 1}")
        if any(left or right for left, right in frames[:start]):
            raise ValueError("unexpected non-silent samples before diagnostic pattern")
        for i, (left, right) in enumerate(frames[start : start + expected_count]):
            expected = (i % 4093 - 2046) * gain
            if abs(left - expected) > 1 or abs(right + expected) > 1:
                raise ValueError(
                    f"frame {i}: expected {expected}, {-expected}, got {left}, {right}"
                )
        frames = frames[start + expected_count :]
    if any(left or right for left, right in frames):
        raise ValueError("unexpected non-silent samples after diagnostic pattern")
    print(f"PASS: all {copies * expected_count} stereo diagnostic frames delivered in order")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--qemu", type=Path, default=Path("build/tools/qemu-build/qemu-system-x86_64")
    )
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--root", type=Path, help="disposable application test root")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--iommu", choices=("amd", "intel"), default="amd")
    parser.add_argument("--controller", choices=("virtio", "ich6", "ich9", "usb"), default="virtio")
    parser.add_argument(
        "--codec", choices=("hda-duplex", "hda-output", "hda-micro"), default="hda-duplex"
    )
    parser.add_argument("--address", type=int, choices=range(15), default=0)
    parser.add_argument("--copies", type=int, default=1, help="expected diagnostic patterns")
    parser.add_argument("--streams", type=int, default=2)
    parser.add_argument(
        "--scenario",
        choices=(
            "playback",
            "duplex",
            "loopback",
            "stress",
            "recovery",
            "driver-loss",
            "routes",
            "unplug",
            "reopen",
        ),
        default="playback",
    )
    parser.add_argument("--timeout", type=float, default=25)
    parser.add_argument("--cpus", type=int, default=4)
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.copies < 1:
        parser.error("expected a positive pattern count")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    wav, serial = out / "output.wav", out / "serial.log"
    serial.unlink(missing_ok=True)
    wav.unlink(missing_ok=True)
    second = out / "second.wav"
    second.unlink(missing_ok=True)
    ports = [5, 7] if args.root else [7]
    if args.scenario == "routes" and (args.controller != "virtio" or args.streams != 2):
        parser.error("routes requires two VirtIO streams and a separate HDA device")
    profile = native_wait_profile()
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        qmp, qtest = Path(tmp) / "qmp", Path(tmp) / "qt"
        cmd = [
            str(args.qemu),
            "-accel",
            "kvm",
            "-machine",
            "q35,kernel-irqchip=split",
            "-smp",
            str(args.cpus),
            "-m",
            "8192M",
            *native_wait_args("host,migratable=off", profile),
            "-drive",
            f"file={args.disk.resolve()},format=raw,if=ide,index=0",
            "-boot",
            "c",
            "-display",
            "none",
            "-monitor",
            "none",
            "-serial",
            f"file:{serial}",
            "-nic",
            "none",
            "-snapshot",
            "-no-reboot",
            "-no-shutdown",
            *uefi.flags(args, tmp),
            *iommu_flags(args.iommu),
            "-S",
            "-qmp",
            f"unix:{qmp},server=on,wait=off",
            "-qtest",
            f"unix:{qtest},server=on,wait=off",
            "-qtest-log",
            "/dev/null",
        ]
        if args.scenario == "unplug":
            if args.controller != "usb":
                parser.error("unplug requires --controller usb")
            cmd[cmd.index("-machine") + 1] += ",i8042=off"
        if args.root:
            cmd.extend(
                [
                    "-device",
                    "pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5",
                    "-device",
                    "ich9-ahci,id=storage,bus=storageport,addr=0",
                    "-drive",
                    f"file={args.root.resolve()},format=raw,if=none,id=data0,cache=writeback",
                    "-device",
                    "ide-hd,drive=data0,bus=storage.0,logical_block_size=512,physical_block_size=4096",
                ]
            )
        if args.scenario != "loopback":
            audio = (
                "none,id=snd"
                if args.scenario == "duplex"
                else f"wav,id=snd,path={wav},out.frequency=48000"
            )
            cmd.extend(
                [
                    "-audiodev",
                    audio + ",timer-period=2000",
                    "-device",
                    "pcie-root-port,id=soundport,bus=pcie.0,addr=7,chassis=7,hotplug=off",
                ]
            )
            if args.controller == "virtio":
                cmd.extend(
                    [
                        "-device",
                        f"virtio-sound-pci,bus=soundport,addr=0,audiodev=snd,iommu_platform=on,streams={args.streams}",
                    ]
                )
            elif args.controller == "usb":
                cmd.extend(
                    [
                        "-device",
                        "qemu-xhci,id=usb,bus=soundport,addr=0,msi=on,msix=off",
                        "-device",
                        "usb-kbd,bus=usb.0",
                        "-device",
                        "usb-audio,id=testaudio,bus=usb.0,audiodev=snd,multi=on",
                    ]
                )
            else:
                controller = "intel-hda" if args.controller == "ich6" else "ich9-intel-hda"
                cmd.extend(
                    [
                        "-device",
                        f"{controller},id=hda,bus=soundport,addr=0,msi=on",
                        "-device",
                        f"{args.codec},bus=hda.0,cad={args.address},audiodev=snd",
                    ]
                )
        if args.scenario == "routes":
            ports.append(8)
            cmd.extend(
                [
                    "-audiodev",
                    f"wav,id=second,path={second},out.frequency=48000,timer-period=2000",
                    "-device",
                    "pcie-root-port,id=otherport,bus=pcie.0,addr=8,chassis=8,hotplug=off",
                    "-device",
                    "ich9-intel-hda,id=hda,bus=otherport,addr=0,msi=on",
                    "-device",
                    "hda-output,bus=hda.0,cad=5,audiodev=second",
                ]
            )
        with (out / "qemu.log").open("wb") as log:
            vm = subprocess.Popen(cmd, stdout=log, stderr=log)
            try:
                monitor = Qmp(qmp, vm, min(10, args.timeout))
                try:
                    if args.scenario != "loopback":
                        pci_group_fixture.configure(qtest, True, ports=tuple(ports))
                    monitor.command("cont")
                    end = time.monotonic() + args.timeout
                    output = ""
                    unplugged = readded = typed = False
                    while vm.poll() is None and time.monotonic() < end:
                        if serial.exists():
                            output = re.sub(
                                r"\x1b\[[0-9;]*m", "", serial.read_text(errors="replace")
                            )
                            if args.scenario == "unplug":
                                if not unplugged and "audio: unplug active interface" in output:
                                    monitor.command("device_del", {"id": "testaudio"})
                                    unplugged = True
                                if not readded and "audio: waiting for replacement" in output:
                                    monitor.command(
                                        "device_add",
                                        {
                                            "driver": "usb-audio",
                                            "id": "newaudio",
                                            "bus": "usb.0",
                                            "audiodev": "snd",
                                        },
                                    )
                                    readded = True
                                # Prove an unrelated endpoint still works, with no PS/2 fallback.
                                if not typed and "keytest: ready>" in output:
                                    for key in ("a", "ret"):
                                        monitor.command(
                                            "human-monitor-command",
                                            {"command-line": f"sendkey {key} 20"},
                                        )
                                        time.sleep(0.06)
                                    typed = True
                            complete = "audio qualification" in output
                            if args.scenario == "unplug" and not args.root:
                                complete &= "keytest: received: a" in output
                            if (
                                complete
                                or "audio qualification FAILED" in output
                                or "[panic]" in output
                            ):
                                break
                        time.sleep(0.04)
                    print("\n".join(output.splitlines()[-16:]))
                    if (
                        "audio qualification passed" not in output
                        or f"native wait backend={profile}" not in output
                    ):
                        raise RuntimeError("guest audio validation failed")
                    if args.scenario == "unplug" and not args.root and "keytest: received: a" not in output:
                        raise RuntimeError("USB keyboard unavailable after audio detach")
                    monitor.command("quit")
                    vm.wait(timeout=5)
                finally:
                    monitor.close()
            finally:
                vm.terminate()
                try:
                    vm.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    if args.scenario == "routes":
        if "audio: first device VirtIO" in output:
            check_pcm(wav)
            check_pcm(second, gain=2)
        else:
            check_pcm(second)
            check_pcm(wav, gain=2)
    if args.scenario in ("playback", "stress", "recovery", "driver-loss", "unplug", "reopen"):
        check_pcm(
            wav,
            240000 if args.scenario == "stress" else 48000,
            args.copies,
            usb=args.controller == "usb",
        )


if __name__ == "__main__":
    main()
