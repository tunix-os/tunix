"""Check the signed Tunix GPU driver's final scanout through QMP."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from iommu_test import qmp_commands
from pci_group_fixture import configure
from qemu_affinity import Qmp, host_topology, plan, pin_vcpus, pin_helpers, verify_affinity
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags, native_wait_args, native_wait_profile


def qualify(args, work, console_check=None):
    variables = work / 'vars.fd'
    shutil.copyfile(args.vars, variables)
    serial, control, qtest = (work / name for name in ('serial', 'qmp', 'qtest'))
    gl = getattr(args, 'virgl', False)
    model = 'virtio-vga-gl' if gl else 'virtio-vga'
    display = getattr(args, 'display', None) or ('egl-headless' if gl else 'none')
    command = [args.qemu, '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
               '-m', str(GUEST_MEMORY_MIB), '-smp', '2',
               *native_wait_args('host,migratable=off', native_wait_profile()),
               '-drive', f'file={args.image},format=raw,if=ide,index=0', '-snapshot',
               '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={args.code}',
               '-drive', f'if=pflash,format=raw,unit=1,file={variables}',
               '-vga', 'none', '-display', display, '-nic', 'none', '-monitor', 'none',
               '-device', 'pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1',
               '-device', f'{model},bus=gpurp,iommu_platform=on,max_outputs=1',
               *iommu_flags(args.vendor), '-serial', f'file:{serial}',
               '-qmp', f'unix:{control},server=on,wait=off',
               '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null', '-S']
    if gl:
        command += ['-vnc', f'unix:{work}/display.sock']

    def capture(path):
        if gl:
            subprocess.run(['vncdo', '-t', '10', '--nocursor', '-s', str(work / 'display.sock'),
                            'capture', str(path.with_suffix('.png'))], check=True)
            subprocess.run(['convert', str(path.with_suffix('.png')), '-depth', '8',
                            'ppm:' + str(path)], check=True)
        else:
            qmp_commands(control, [('screendump', {'filename': str(path)})])

    if getattr(args, 'root', None):
        command += ['-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                    '-device', 'ich9-ahci,id=storage,bus=storageport,addr=0',
                    '-drive', f'file={args.root},format=raw,if=none,id=rootdata,snapshot=on',
                    '-device', 'ide-hd,drive=rootdata,bus=storage.0']
        command += ['-device', 'pcie-root-port,id=rp2,bus=pcie.0,addr=3,chassis=2',
                    '-device', 'e1000e,id=nic0,bus=rp2,romfile=,netdev=wire',
                    '-netdev', 'user,id=wire']
    if console_check:
        idx = command.index(f'{model},bus=gpurp,iommu_platform=on,max_outputs=1')
        width, height = getattr(args, 'boot_size', (1920, 1080))
        command[idx] += f',xres={width},yres={height}'
        if getattr(args, 'modeset', False):
            # A valid 4K request must exhaust backend resources while the
            # overlapping 720p and 1080p fronts still fit.
            command[idx] += ',max_hostmem=32M'
    if getattr(args, 'check_gtk_window', False):
        command += ['-name', work.name]
    trace = work / 'flush.log'
    command += ['-trace', f'enable=virtio_gpu_cmd_res_flush,file={trace}']
    if gl:
        command += ['-trace', f'enable=virtio_gpu_capset_info,file={trace}']
    placement = plan(host_topology(), 2, 1) if getattr(args, 'affinity_report', None) else None
    if placement:
        command = ['taskset', '-c', ','.join(map(str, placement['helper_cpus'])), *command]
    process = subprocess.Popen(command)
    try:
        configure(qtest, True, ports=(2, 3, 5) if getattr(args, "root", None) else (2,))
        record = None
        if placement:
            monitor = Qmp(control, process)
            try:
                record = pin_vcpus(monitor, process, placement['vcpu_cpus'], placement['helper_cpus'])
                record['placement'] = placement
            finally:
                monitor.close()

        def checkpoint():
            if record:
                record['moved_helpers'] = pin_helpers(process, record)
                record['checkpoint'] = verify_affinity(process, record)

        qmp_commands(control, [('cont', {})])
        if console_check:
            console_check(serial, control, trace, work, checkpoint, capture)
            if record:
                record['after'] = verify_affinity(process, record)
                args.affinity_report.write_text(json.dumps(record, indent=2) + '\n')
            return
        deadline = time.monotonic() + 120
        live_pixels = False
        while time.monotonic() < deadline and process.poll() is None:
            log = serial.read_bytes()
            if not live_pixels and b'advertised GPU mode visible ' in log:
                geometry = log.split(b'advertised GPU mode visible ')[1].splitlines()[0].strip()
                width, height = map(int, geometry.split(b'x'))
                ppm = work / 'advertised.ppm'
                capture(ppm)
                header, size, maximum, pixels = ppm.read_bytes().split(b'\n', 3)
                if (header, size, maximum) != (b'P6', f'{width} {height}'.encode(), b'255'):
                    raise RuntimeError('driver did not select the advertised mode')
                row = bytearray(width * 3)
                row[0::3] = bytes(x & 255 for x in range(width))
                row[2::3] = bytes([0x79]) * width
                for y in range(height):
                    row[1::3] = bytes([y & 255]) * width
                    if pixels[y*len(row):(y+1)*len(row)] != row:
                        raise RuntimeError(f'advertised scanout differs on row {y}')
                live_pixels = True
            if args.production and b'production GPU session passed' in log and live_pixels:
                return
            if (b'GPU retirement and fresh scanout passed' in log and
                    b'signed GPU service ready; drivers=1' in log):
                break
            if b'[panic]' in log or b'GPU startup stopped' in log:
                raise RuntimeError(log[-2000:])
            time.sleep(.1)
        else:
            raise RuntimeError(serial.read_bytes()[-2000:])
        if not live_pixels:
            raise RuntimeError('missing advertised-mode scanout')
        if gl:
            caps = [line for line in trace.read_text().splitlines() if 'virtio_gpu_capset_info' in line]
            if not any(' id 1 ' in line or ' id 2 ' in line for line in caps):
                raise RuntimeError('accelerated fixture did not discover a VirGL capset')
            print('\n'.join(caps))
        for line in log.splitlines():
            if b'GPU renderer 32' in line or b'virtio-gpu: capset=' in line:
                print(line.decode())
        ppm = work / 'scanout.ppm'
        capture(ppm)
        expected = bytes(c for y in range(48) for x in range(80) for c in (x, y, 0xa8 if y == 0 and x < 32 else 0x57))
        if ppm.read_bytes().split(b'\n', 3) != [b'P6', b'80 48', b'255', expected]:
            raise RuntimeError('unexpected framebuffer dimensions or RGB pixels')
        # Each driver incarnation changes opposite corners. A bounding-box
        # flush here would invalidate the entire front for two changed pixels.
        lines = trace.read_text().splitlines()
        for x, y in ((0, 0), (64, 63)):
            suffix = f'res 0x1, w 1, h 1, x {x}, y {y}'
            if sum(line.endswith(suffix) for line in lines) < 2:
                raise RuntimeError(f'missing sparse GPU flush at {x},{y}: {lines[-12:]}')
    finally:
        process.terminate()
        process.wait()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('qemu', 'image', 'code', 'vars'):
        parser.add_argument('--' + option, required=True)
    parser.add_argument('--virgl', action='store_true', help='use the accelerated model and qualify 3D transport in self-test guests')
    parser.add_argument('--production', action='store_true',
                        help='verify the ordinary driver with only the supervisor client instrumented')
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    with tempfile.TemporaryDirectory() as path:
        qualify(parser.parse_args(), Path(path))
    print('Signed GPU driver scanout passed')
