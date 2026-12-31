# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the signed Tunix GPU driver's final scanout through QMP."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from iommu_test import qmp_commands
from pci_group_fixture import configure
from qemu_affinity import Qmp, host_topology, plan, pin_vcpus, pin_helpers, verify_affinity
from qemu_platform import (GUEST_MEMORY_MIB, gpu_aperture, gpu_device_suffix, iommu_flags, native_wait_args,
                           native_wait_profile)


def serial_field(log, marker):
    """Return the value from a complete serial record."""
    _, found, rest = log.partition(marker)
    value, newline, _ = rest.partition(b'\n')
    return value.strip() if found and newline else None


def qualify(args, work, console_check=None, remote_socket=None, diagnostics=None):
    variables = work / 'vars.fd'
    shutil.copyfile(args.vars, variables)
    serial, control, qtest = (work / name for name in ('serial', 'qmp', 'qtest'))
    gl = getattr(args, 'virgl', False)
    model = 'virtio-vga-gl' if gl else 'virtio-vga'
    display = getattr(args, 'display', None) or ('egl-headless' if gl else 'none')
    primary_slot, secondary_slot = (4, 2) if getattr(args, 'reverse_ports', False) else (2, 4)
    gpu = f'{model},bus=gpurp,iommu_platform=on,max_outputs=1'
    gpu += gpu_device_suffix(model)
    if getattr(args, 'boot_size', None):
        width, height = args.boot_size
        gpu += f',xres={width},yres={height}'
    if console_check and getattr(args, 'modeset', False):
        # Exhaust backend resources on a 4K candidate while overlapping 720p
        # and 1080p fronts can still be admitted.
        gpu += ',max_hostmem=32M'
    iommu = iommu_flags(args.vendor)
    machine = 'q35,kernel-irqchip=split'
    memory = []
    if remote_socket:
        machine += ',memory-backend=guest'
        memory = ['-object', f'memory-backend-memfd,id=guest,share=on,size={GUEST_MEMORY_MIB}M']
        iommu = [arg + ',caching-mode=on' if arg.startswith('intel-iommu,') else arg
                 for arg in iommu]
    command = [args.qemu, *memory, '-machine', machine, '-accel', 'kvm',
               '-m', str(GUEST_MEMORY_MIB), '-smp', '2',
               *native_wait_args('host,migratable=off', native_wait_profile()),
               '-drive', f'file={args.image},format=raw,if=ide,index=0', '-snapshot',
               '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={args.code}',
               '-drive', f'if=pflash,format=raw,unit=1,file={variables}',
               '-vga', 'none', '-display', display, '-nic', 'none', '-monitor', 'none',
               '-device', f'pcie-root-port,id=gpurp,bus=pcie.0,addr={primary_slot},chassis=1',
               '-device', gpu,
               *iommu, '-serial', f'file:{serial}',
               '-qmp', f'unix:{control},server=on,wait=off',
               '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null', '-S']
    two = getattr(args, 'two_gpus', False)
    if two:
        secondary = 'virtio-vga,bus=secondary,iommu_platform=on,max_outputs=1,xres=1024,yres=768'
        if remote_socket:
            secondary = json.dumps({'driver': 'vfio-user-pci', 'bus': 'secondary', 'rombar': 0,
                                    'socket': {'type': 'unix', 'path': str(remote_socket)}})
        command += ['-device', f'pcie-root-port,id=secondary,bus=pcie.0,addr={secondary_slot},chassis=4',
                    '-device', secondary]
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
    if getattr(args, 'check_gtk_window', False):
        command += ['-name', work.name]
    trace = work / 'flush.log'
    command += ['-trace', f'enable=virtio_gpu_cmd_res_flush,file={trace}']
    if gl:
        command += ['-trace', f'enable=virtio_gpu_capset_info,file={trace}']
        for event in ('res_xfer_toh_2d', 'res_xfer_toh_3d', 'res_xfer_fromh_3d', 'ctx_submit'):
            command += ['-trace', f'enable=virtio_gpu_cmd_{event},file={trace}']
    placement = plan(host_topology(), 2, 1) if getattr(args, 'affinity_report', None) else None
    if placement:
        command = ['taskset', '-c', ','.join(map(str, placement['helper_cpus'])), *command]
    process = subprocess.Popen(command, stderr=diagnostics)
    try:
        ports = [primary_slot]
        if two:
            ports.append(secondary_slot)
        if getattr(args, 'root', None):
            ports.extend((3, 5))
        configure(qtest, True, ports=ports)
        record = None
        if placement:
            monitor = Qmp(control, process)
            try:
                # Host graphics libraries may set their own affinity while
                # initializing the device, even before QEMU leaves -S.
                startup = pin_helpers(process, dict(vcpus=monitor.command('query-cpus-fast'),
                                                   helper_cpus=placement['helper_cpus']))
                record = pin_vcpus(monitor, process, placement['vcpu_cpus'], placement['helper_cpus'])
                record['startup_helpers'] = startup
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
        if two:
            deadline = time.monotonic() + 45
            while process.poll() is None and time.monotonic() < deadline:
                log = serial.read_bytes()
                scoped = f'console-test: scoped display providers=2 renderers={int(gl) + int(bool(remote_socket))}'.encode()
                if (scoped in log and b'console-test: terminal rebound to surviving GPU' in log and
                        b'console-test: replacement GPU repainted terminal' in log):
                    print('Two GPU drivers enrolled; the selected display restarted and repainted the VT')
                    return
                if b'[panic]' in log: break
                time.sleep(.1)
            raise RuntimeError(log[-4000:])
        checkpoint()
        deadline = time.monotonic() + 120
        live_pixels = False
        accelerated = False
        resized = False
        small_trace_end = 0
        while time.monotonic() < deadline and process.poll() is None:
            log = serial.read_bytes()
            geometry = serial_field(log, b'advertised GPU mode visible ')
            if not live_pixels and geometry is not None:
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
            if gl and not accelerated and b'accelerated GPU front visible' in log:
                ppm = work / 'accelerated.ppm'
                capture(ppm)
                header, size, maximum, pixels = ppm.read_bytes().split(b'\n', 3)
                if (header, size, maximum) != (b'P6', b'64 48', b'255'):
                    raise RuntimeError('accelerated texture did not set the scanout size')
                colors = set(tuple(pixels[i:i+3]) for i in range(0, len(pixels), 3))
                if colors != {(0, 0, 128), (0, 0, 129)}:
                    raise RuntimeError(f'accelerated texture scanout pixels differ: {colors}')
                accelerated = True
                checkpoint()
                small_trace_end = len(trace.read_text().splitlines())
            timing = serial_field(log, b'accelerated GPU resized ') if gl else None
            if not resized and timing is not None:
                dimensions = timing.split(b':', 1)[0]
                width, height = map(int, dimensions.split(b'x'))
                ppm = work / 'accelerated-resized.ppm'
                capture(ppm)
                parts = ppm.read_bytes().split(b'\n', 3)
                if parts != [b'P6', f'{width} {height}'.encode(), b'255', bytes((182, 119, 18)) * width * height]:
                    raise RuntimeError('accelerated resize did not preserve the submitted RGB color')
                scanout_trace = trace.read_text().splitlines()[small_trace_end:]
                if any('res_xfer_' in line for line in scanout_trace):
                    raise RuntimeError('scanout resize or presentation transferred pixels through guest RAM')
                if sum('ctx_submit' in line for line in scanout_trace) < 120:
                    raise RuntimeError('GPU submission trace is incomplete')
                if record:
                    record['measurement_end'] = verify_affinity(process, record)
                print('accelerated GPU resized ' + timing.decode())
                resized = True
            if args.production and b'production GPU session passed' in log and live_pixels:
                rendered = b'independent unprivileged GPU contexts fenced' in log
                if rendered != gl or resized != gl:
                    raise RuntimeError('production render availability differs from selected GPU')
                if record:
                    record['after'] = verify_affinity(process, record)
                    args.affinity_report.write_text(json.dumps(record, indent=2) + '\n')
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
            if not resized:
                raise RuntimeError("accelerated scanout qualification missing")
            if b"independent unprivileged GPU contexts fenced" not in log:
                raise RuntimeError("render context qualification missing")
            # One DMA pixel lane and, if negotiated, one host-visible buffer.
            mappings = 2 if gpu_aperture(model) else 1
            retirement = f'GPU restart retired render mappings={mappings}'
            if retirement.encode() not in log:
                raise RuntimeError('missing client mapping retirement on driver restart')
            print(retirement)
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
        if record:
            record['post_reset_helpers'] = pin_helpers(process, record)
            record['after'] = verify_affinity(process, record)
            args.affinity_report.write_text(json.dumps(record, indent=2) + '\n')
    finally:
        process.terminate()
        process.wait()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('qemu', 'image', 'code', 'vars'):
        parser.add_argument('--' + option, required=True)
    parser.add_argument('--virgl', action='store_true', help='use the accelerated model and qualify 3D transport in self-test guests')
    parser.add_argument('--two-gpus', action='store_true', help='check two independently discovered GPU scopes')
    parser.add_argument('--production', action='store_true',
                        help='verify the ordinary driver with only the supervisor client instrumented')
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    parser.add_argument('--boot-size', nargs=2, type=int, metavar=('WIDTH', 'HEIGHT'))
    parser.add_argument('--affinity-report', type=Path)
    parser.add_argument('--remote-gpu-server', help='VFIO-user server QEMU for a second accelerated GPU')
    args = parser.parse_args()
    if args.remote_gpu_server and not (args.two_gpus and args.virgl and args.vendor == 'intel'):
        parser.error('remote GPU requires --two-gpus --virgl --vendor intel')
    for args.reverse_ports in ((False, True) if args.two_gpus else (False,)):
        with tempfile.TemporaryDirectory() as path:
            work = Path(path)
            if args.remote_gpu_server:
                from display_remote_gpu import remote_gpu
                with remote_gpu(args.remote_gpu_server, work) as socket, tempfile.TemporaryFile() as diagnostics:
                    try:
                        qualify(args, work, remote_socket=socket, diagnostics=diagnostics)
                    finally:
                        diagnostics.seek(0)
                        for line in diagnostics:
                            if b'vfio_container_dma_map(' in line or b'vfio_container_dma_unmap(' in line:
                                raise RuntimeError(line.decode(errors='replace').strip())
                            # Preserve other host diagnostics. QEMU also reports byte reads
                            # on reserved VGA offsets while firmware probes the remote BAR.
                            sys.stderr.buffer.write(line)
            else:
                qualify(args, work)
    print('Signed GPU driver scanout passed')
