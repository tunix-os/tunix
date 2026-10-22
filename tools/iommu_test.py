#!/usr/bin/env python3
"""Bounded two-vCPU Q35 DMA isolation qualification; retains failure evidence."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
import uefi


def run(args, vendor):
    label = f'{"uefi" if args.uefi else "bios"}-{vendor}'
    args.output.mkdir(parents=True, exist_ok=True)
    serial = (args.output / f'{label}.serial').resolve()
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-iommu-') as work:
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split',
                   '-accel', 'kvm', '-cpu', 'host,migratable=off', '-smp', '2', '-m', args.memory,
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', 'pcie-root-port,id=rp1,bus=pcie.0,addr=2,chassis=1',
                   '-device', 'pcie-pci-bridge,id=bridge1,bus=rp1',
                   '-device', 'edu,bus=bridge1,addr=1',
                   '-device', 'pcie-root-port,id=rp2,bus=pcie.0,addr=3,chassis=2',
                   '-device', 'pcie-pci-bridge,id=bridge2,bus=rp2',
                   '-device', 'edu,bus=bridge2,addr=1',
                   '-device', 'intel-iommu,intremap=on' if vendor == 'intel' else 'amd-iommu,dma-remap=on',
                   *uefi.flags(args, work)]
        if args.trace:
            command += ['-trace', f'enable={"amdvi" if vendor == "amd" else "vtd"}_*,file={(args.output / (label + ".trace")).resolve()}']
        (args.output / f'{label}.command.json').write_text(json.dumps(command, indent=2) + '\n')
        with (args.output / f'{label}.qemu.log').open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if 'keytest: ready>' in text:
                        break
                    if process.poll() is not None or 'laboratory isolation failed; hardware/backing retained' in text:
                        raise RuntimeError(f'{label}: failed, see {serial}')
                    time.sleep(.1)
                else:
                    raise RuntimeError(f'{label}: timed out, see {serial}')
                for marker in ['iommu: allowed bidirectional DMA and surrounding canaries verified',
                               'iommu: DMA permissions/unmapped/foreign/retired faults verified; canaries intact']:
                    if marker not in text:
                        raise RuntimeError(f'{label}: missing evidence {marker}')
                if args.require_high and 'iommu: DMA backing above 4 GiB verified' not in text:
                    raise RuntimeError(f'{label}: high backing not exercised')
                print(f'PASS {label}: real DMA translation, permissions, isolation and invalidation')
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=['intel', 'amd', 'both'], default='intel')
    parser.add_argument('--memory', default='512M')
    parser.add_argument('--require-high', action='store_true')
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--timeout', type=float, default=90)
    uefi.arguments(parser)
    args = parser.parse_args()
    for vendor in ['intel', 'amd'] if args.vendor == 'both' else [args.vendor]:
        run(args, vendor)


if __name__ == '__main__':
    main()
