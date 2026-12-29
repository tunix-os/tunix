#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Install a dynamically linked upstream library consumer onto a disposable disk."""

import argparse
from pathlib import Path
import struct
import subprocess
import wave

import root_image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--guest", type=Path, required=True)
    parser.add_argument("--compat", action="store_true")
    parser.add_argument("--capture", action="store_true")
    parser.add_argument("--unplug", action="store_true")
    args = parser.parse_args()
    sdk = args.build.resolve() / "sdk"
    ports = args.build.resolve() / "ports-root"
    vm = args.guest.resolve()
    app = vm / "audio-qualification"
    program = (
        ["tests/audio_compat.c", "-ljack", "-lsndfile"]
        if args.compat
        else ["tests/audio_apps.c", "-lasound", "-lSDL2_mixer", "-lSDL2"]
    )
    subprocess.run(
        [
            sdk / "bin/x86_64-unknown-tunix-cc",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-isystem",
            ports / "usr/include/SDL2",
            "-isystem",
            ports / "usr/include",
            "-L",
            ports / "usr/lib",
            "-Wl,-rpath-link," + str(ports / "usr/lib"),
            *program,
            "-ltunix-audio",
            "-o",
            app,
        ],
        check=True,
    )
    diagnostic = vm / "diagnostic.wav"
    with wave.open(str(diagnostic), "wb") as w:
        w.setparams((2, 2, 48000, 0, "NONE", "PCM"))
        w.writeframes(
            b"".join(struct.pack("<hh", x % 4093 - 2046, 2046 - x % 4093) for x in range(48000))
        )
    files = [(app, "usr/bin/audio-qualification"), (diagnostic, "tmp/diagnostic.wav")]
    if not args.compat:
        # Exercise the native WAVEFORMATEXTENSIBLE reader. Use the front
        # channels only so the host can compare the stereo output exactly.
        surround = vm / "surround.wav"
        fmt = struct.pack(
            "<HHIIHHHHII12s",
            0xFFFE,
            6,
            48000,
            48000 * 12,
            12,
            16,
            22,
            16,
            0x60F,
            1,
            bytes.fromhex("00001000800000aa00389b71"),
        )
        pcm = b"".join(struct.pack("<hh8x", x % 4093 - 2046, 2046 - x % 4093) for x in range(48000))
        surround.write_bytes(
            struct.pack("<4sI8sI", b"RIFF", 20 + len(fmt) + len(pcm), b"WAVEfmt ", len(fmt))
            + fmt
            + struct.pack("<4sI", b"data", len(pcm))
            + pcm
        )
        files.append((surround, "tmp/surround.wav"))
    if args.unplug:
        silence = vm / "detach.wav"
        with wave.open(str(silence), "wb") as w:
            w.setparams((2, 2, 48000, 0, "NONE", "PCM"))
            w.writeframes(bytes(48000 * 4 * 10))
        files.append((silence, "tmp/detach.wav"))
    if args.capture:
        marker = vm / "capture-test"
        marker.write_text("Synthetic input only.\n")
        files.append((marker, "tmp/capture-test"))
    root_image.create(
        vm / "audio.img",
        vm / "userspace",
        "busybox",
        login="autologin",
        packages=ports,
        replace=True,
        fixture_files=files,
    )


if __name__ == "__main__":
    main()
