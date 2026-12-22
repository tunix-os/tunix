# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Control Linux THP for one QEMU process and record its backing at sample end."""
import os
from pathlib import Path
import sys


def policy():
    value = os.environ.get("HOST_THP", "inherit")
    if value not in ("inherit", "off"):
        raise ValueError("HOST_THP must be inherit or off")
    return value


def command(argv):
    # A separate launcher avoids running Python in a threaded preexec_fn.
    # exec preserves both our PID (for placement) and the per-process THP flag.
    if policy() == "off":
        return [sys.executable, str(Path(__file__).resolve()), "--disable-thp", *argv]
    return argv


def snapshot(process):
    """Take a whole-emulator sample, outside the measured interval."""
    proc = Path("/proc") / str(process.pid)
    thp = Path("/sys/kernel/mm/transparent_hugepage")
    result = {"policy": policy()}
    for setting in ("enabled", "defrag"):
        path = thp / setting
        result[setting] = path.read_text().strip() if path.exists() else "absent"
    for path in (proc / "status", proc / "smaps_rollup"):
        for line in path.read_text().splitlines():
            key, _, value = line.partition(":")
            if key in ("THP_enabled", "Rss", "AnonHugePages", "ShmemPmdMapped", "FilePmdMapped"):
                result[key] = value.strip()
    if policy() == "off" and (result.get("THP_enabled") != "0" or
                              result.get("AnonHugePages") != "0 kB"):
        raise RuntimeError(f"cannot verify small host pages for QEMU: {result}")
    return result


if __name__ == "__main__":
    import ctypes

    # Linux prctl.h, PR_SET_THP_DISABLE. Do not change host-wide policy.
    libc = ctypes.CDLL(None, use_errno=True)
    if len(sys.argv) < 3 or sys.argv[1] != "--disable-thp":
        raise SystemExit("use through the benchmark's HOST_THP=off option")
    if libc.prctl(41, ctypes.c_ulong(1), *(ctypes.c_ulong(0),) * 3) != 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))
    os.execvp(sys.argv[2], sys.argv[2:])
