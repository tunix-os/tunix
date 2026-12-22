#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Boot the actual raw disk in QEMU and require kernel serial output."""
import argparse
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile
import time
from qemu_affinity import (Qmp, cpu_list, host_topology, pin_helpers, pin_vcpus,
                           validate_pins, verify_affinity)
import uefi
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags, native_wait_args, native_wait_profile

EXPECTED = b"tunix: interrupt and kthread bring-up complete"
SGR = re.compile(rb"\x1b\[[0-9;]*m")


LOCAL_QEMU = Path(__file__).resolve().parent.parent / "build/tools/qemu-build/qemu-system-x86_64"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default=str(LOCAL_QEMU))
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--memory", default=str(GUEST_MEMORY_MIB))
    parser.add_argument("--cpu", default="host,migratable=off")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="kvm")
    parser.add_argument("--cpu-pm", action="store_true", help="enable KVM native monitor waits (QEMU cpu-pm)")
    parser.add_argument("--native-wait", nargs="?", const="auto", choices=("auto", "mwaitx", "waitpkg"),
                        help="require native wait execution in the guest (default profile from QEMU_WAIT)")
    parser.add_argument("--cpus", type=int, default=1)
    parser.add_argument("--topology", help="QEMU -smp topology, e.g. 6,sockets=2,cores=3,threads=1")
    parser.add_argument("--vcpu-cpus", help="ordered host CPU list, one singleton affinity per vCPU")
    parser.add_argument("--helper-cpus", help="host CPU list for QEMU's other threads")
    parser.add_argument("--affinity-report", type=Path, help="retain verified before/after affinity JSON")
    parser.add_argument("--pin-checkpoint", help="pre-measurement guest marker to rehome late helpers")
    parser.add_argument("--pin-measurement-start", help="marker after checkpoint; fail if checkpoint was missed")
    parser.add_argument("--machine", default="pc")
    parser.add_argument("--hpet-intcap", help="override QEMU HPET routing mask, e.g. 0x00f00000")
    parser.add_argument("--expect", default=EXPECTED.decode("ascii"))
    parser.add_argument("--expect-any", action="append", default=[], help="additional acceptable result, for optional backends")
    parser.add_argument("--require", action="append", default=[], help="require each additional serial marker at completion")
    parser.add_argument('--iommu', choices=('none', 'amd', 'intel'), default='none')
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.iommu != 'none' and (args.machine.split(',')[0] != 'q35' or
                                 'kernel-irqchip=split' not in args.machine.split(',')):
        parser.error('--iommu requires a Q35 machine with split IRQ chip')
    if args.timeout <= 0:
        parser.error("timeout must be positive")
    if args.cpus < 1:
        parser.error("cpus must be positive")
    if args.cpu_pm and args.accel != "kvm":
        parser.error("--cpu-pm requires --accel kvm")
    cpu_args = ['-cpu', args.cpu]
    if args.native_wait:
        if args.accel != 'kvm' or args.cpu_pm:
            parser.error('--native-wait selects CPU power management and requires KVM')
        try:
            profile = native_wait_profile(None if args.native_wait == 'auto' else args.native_wait)
            cpu_args = native_wait_args(args.cpu, profile)
        except ValueError as error:
            parser.error(str(error))
        args.require.append(f'init: native wait backend={profile}')
    pinned = args.vcpu_cpus is not None
    if bool(args.pin_checkpoint) != bool(args.pin_measurement_start) or (args.pin_checkpoint and not pinned):
        parser.error('checkpoint requires pinning and both checkpoint/measurement-start markers')
    if any((pinned, args.helper_cpus is not None, args.affinity_report is not None)):
        if not all((pinned, args.helper_cpus is not None, args.affinity_report is not None)):
            parser.error("pinning requires --vcpu-cpus, --helper-cpus and --affinity-report")
        if args.accel != 'kvm':
            parser.error('per-vCPU pinning requires KVM')
        try:
            pins, helpers = cpu_list(args.vcpu_cpus), cpu_list(args.helper_cpus)
            host = host_topology()
            validate_pins(pins, helpers, host)
            if len(pins) != args.cpus:
                raise ValueError('pin count must equal --cpus (also checked against QMP)')
        except ValueError as error:
            parser.error(str(error))
        args.affinity_report.parent.mkdir(parents=True, exist_ok=True)
        args.affinity_report.write_text(json.dumps(dict(verified=False, host=host), indent=2)+'\n')

    # Each boot owns its serial log and QEMU snapshot overlay. Tests never
    # mutate the shared input image while different configurations boot it.
    with tempfile.TemporaryDirectory(prefix="tunix-smoke-") as work:
        serial = Path(work) / "serial.log"
        with (Path(work) / "qemu.log").open("w+b") as log:
            environment = os.environ.copy()
            environment["TMPDIR"] = work
            firmware = uefi.flags(args, work) + iommu_flags(args.iommu)
            extra = ["-global", f"hpet.hpet-intcap={args.hpet_intcap}"] if args.hpet_intcap else []
            if args.cpu_pm:
                extra += ["-overcommit", "cpu-pm=on"]
            prefix = []
            if pinned:
                extra += ['-S', '-qmp', f'unix:{work}/qmp.sock,server=on,wait=off']
                extra += ['-name', 'tunix-benchmark,debug-threads=on']
                # All QEMU threads inherit helper affinity; only QMP-identified
                # vCPU threads are broadened to their assigned core before boot.
                prefix = ['taskset', '--cpu-list', args.helper_cpus]
            command = [*prefix,
                args.qemu, "-machine", args.machine, "-accel", args.accel, "-m", args.memory,
                "-smp", args.topology or str(args.cpus),
                *cpu_args,
                "-drive", f"file={args.disk.resolve()},format=raw,if=ide,index=0",
                "-boot", "c", "-display", "none", "-monitor", "none",
                "-serial", f"file:{serial}", "-nic", "none", "-snapshot",
                "-no-reboot", "-no-shutdown", *firmware, *extra,
            ]
            process = subprocess.Popen(command, stdout=log, stderr=log, env=environment)
            qmp = None
            try:
                affinity = None
                if pinned:
                    qmp = Qmp(Path(work) / 'qmp.sock', process, min(10, args.timeout))
                    affinity = pin_vcpus(qmp, process, pins, helpers)
                    affinity.update(host=host, command=command, verified=False)
                    args.affinity_report.write_text(json.dumps(affinity, indent=2)+'\n')
                    qmp.command('cont')
                deadline = time.monotonic() + args.timeout
                output = b""
                while time.monotonic() < deadline:
                    output = serial.read_bytes() if serial.exists() else b""
                    # Match plain text while preserving ANSI colors in displayed logs.
                    # A styled prefix must not split an expected diagnostic marker.
                    plain_output = SGR.sub(b"", output)
                    if args.pin_checkpoint and 'checkpoint' not in affinity:
                        if args.pin_checkpoint.encode('ascii') in plain_output:
                            qmp.command('stop')
                            # Re-read after QMP acknowledges stop: reject delayed
                            # observation rather than measuring partially pinned work.
                            stopped = SGR.sub(b'', serial.read_bytes())
                            if args.pin_measurement_start.encode('ascii') in stopped:
                                raise RuntimeError('missed the pre-measurement pin checkpoint')
                            affinity['moved_helpers'] = pin_helpers(process, affinity)
                            affinity['checkpoint'] = verify_affinity(process, affinity)
                            args.affinity_report.write_text(json.dumps(affinity, indent=2)+'\n')
                            qmp.command('cont')
                    if any(result.encode("ascii") in plain_output for result in [args.expect, *args.expect_any]):

                        # Boot success is distinct from feature-path coverage. A fallback boot
                        # cannot satisfy a requested common-TSC or native-monitor marker.
                        missing = [marker for marker in args.require if marker.encode("ascii") not in plain_output]
                        if missing:
                            raise SystemExit("Boot completed without required markers: " + repr(missing)
                                             + "\nSerial:\n" + output.decode(errors="replace"))
                        print(output.decode("ascii", errors="replace").strip())
                        if pinned:
                            if args.pin_checkpoint and 'checkpoint' not in affinity:
                                raise RuntimeError('missing pre-measurement pin checkpoint')
                            affinity['after'] = verify_affinity(process, affinity)
                            affinity['verified'] = True
                            args.affinity_report.write_text(json.dumps(affinity, indent=2)+'\n')
                        print("PASS: raw disk boot produced expected serial result")
                        return
                    if b"[panic]" in plain_output:
                        raise SystemExit("Guest panic before expected result.\nSerial:\n" +
                                         output.decode(errors="replace"))
                    if process.poll() is not None:
                        break
                    time.sleep(0.1)
                log.seek(0)
                raise SystemExit("Boot failed or timed out.\n" + log.read().decode(errors="replace")
                                 + "\nSerial:\n" + output.decode(errors="replace"))

            # Always reap the child, including failed assertions and timeouts. A
            # stuck VM must not leak vCPU threads into later tests.
            finally:
                if qmp is not None:
                    qmp.close()
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == "__main__":
    main()
