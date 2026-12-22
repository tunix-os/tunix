# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the Tunix GPU command encoder on a Q35 device using QTest and QMP.

The stopped-at-HLT guest supplies RAM. QTest stands in for the PCI provider
and queue owner. This isolates command encoding from guest IRQ and IOMMU setup.
"""
import argparse
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time


class Machine:
    def __init__(self, process):
        self.process = process

    def command(self, line):
        self.process.stdin.write(line + '\n')
        self.process.stdin.flush()
        while True:
            reply = self.process.stdout.readline().strip()
            if reply.startswith('IRQ '):
                continue
            if reply == 'OK' or reply.startswith('OK '):
                return reply[2:].strip()
            raise RuntimeError(f'{line[:64]}: {reply}')

    def write(self, width, address, value):
        self.command(f'write{width} {address} {value}')

    def read(self, width, address):
        return int(self.command(f'read{width} {address}'), 16)

    def blob(self, address, data):
        self.command(f'write {address} {len(data)} 0x{data.hex()}')

    def pci(self, reg, value):
        self.command(f'outl 0xcf8 {0x80002000 + reg}')
        self.command(f'outl 0xcfc {value}')


def qmp(stream, name, **arguments):
    stream.write((json.dumps(dict(execute=name, arguments=arguments)) + '\n').encode())
    while True:
        reply = json.loads(stream.readline())
        if 'event' not in reply:
            if 'return' not in reply:
                raise RuntimeError(reply)
            return


def check_frame(stream, path, expected, width=65, height=64):
    qmp(stream, 'screendump', filename=str(path))
    magic, dimensions, maximum, image = path.read_bytes().split(b'\n', 3)
    assert (magic, dimensions, maximum) == (b'P6', f'{width} {height}'.encode(), b'255')
    # Some QEMU versions include pixman's RGB24 row padding in PPM output.
    pitch, remainder = divmod(len(image), height)
    assert not remainder and pitch in (width * 3, (width * 3 + 3) & ~3)
    corners = [(0, 0), (width-1, 0), (0, height-1), (width-1, height-1)]
    actual = [tuple(image[y*pitch + x*3:y*pitch + x*3 + 3]) for x, y in corners]
    assert actual == expected, (actual, expected)


def enable_dma_domain(machine):
    """Fixture VT-d legacy context for 00:04.0. No identity mappings."""
    root, context, pdpt, directory = 0x200000, 0x201000, 0x202000, 0x203000
    machine.write('q', root, context | 1)
    machine.write('q', context + 0x20 * 16, pdpt | 1)
    machine.write('q', context + 0x20 * 16 + 8, 0x101)  # domain 1, 39-bit AGAW
    machine.write('q', pdpt, directory | 3)
    for physical, pages, leaf, access in [(0x100000, 2, 0x204000, 3),
                                           (0x400000, 9, 0x205000, 1)]:
        # Queue pages are bidirectional. Pixel backing is device-read only.
        iova = physical + 0x10000000
        machine.write('q', directory + ((iova >> 21) & 511) * 8, leaf | 3)
        for page in range(pages):
            index = ((iova >> 12) + page) & 511
            machine.write('q', leaf + index * 8, (physical + page * 4096) | access)
    iommu = 0xfed90000
    machine.write('q', iommu + 0x20, root)
    machine.write('l', iommu + 0x18, 1 << 30)
    assert machine.read('l', iommu + 0x1c) & (1 << 30)
    machine.write('l', iommu + 0x18, 1 << 31)
    assert machine.read('l', iommu + 0x1c) & (1 << 31)


def exercise(machine, stream, path, driver):
    # Known fixture placement chosen on the command line. Production uses
    # discovered PCI capabilities and provider-owned IOVAs.
    machine.pci(0x18, 0xe0000000)
    machine.pci(0x1c, 0)
    enable_dma_domain(machine)
    machine.pci(4, 6)
    common = 0xe0001000
    # Enable MSI-X with function masking. No interrupt is injected by this
    # register/scanout fixture. The guest qualification owns actual IRQ routes.
    machine.command('outl 0xcf8 0x80002098')
    machine.command('outw 0xcfe 0xc000')
    machine.write('b', common + 20, 0)
    while True:
        fields = driver.stdout.readline().split()
        if fields[:1] == ['ready']:
            used, doorbell = map(int, fields[1:])
            break
        if fields[:1] == ['write']:
            machine.write(fields[1], common + int(fields[2]), int(fields[3]))
        elif fields[:1] == ['read']:
            value = machine.read(fields[1], common + int(fields[2]))
            driver.stdin.write(f'{value}\n')
            driver.stdin.flush()
        else:
            raise RuntimeError(f'GPU provider setup failed: {fields}')
    machine.write('b', common + 20, 15)

    pixels = bytearray(65 * 64 * 4)
    colors = [(0, 0, 255), (0, 255, 0), (255, 0, 0), (9, 17, 31)]
    for pos, color in zip([0, 64, 65*63, 65*64-1], colors):
        pixels[pos*4:pos*4+3] = bytes(color)
    machine.blob(0x400000, pixels)
    resized = bytearray(80 * 48 * 4)
    for pos, color in zip([0, 79, 80*47, 80*48-1], reversed(colors)):
        resized[pos*4:pos*4+3] = bytes(color)
    machine.blob(0x405000, resized)
    for seq in range(1, 20):
        if seq == 6:
            # Change two corners in guest memory, transfer only the lower right.
            machine.blob(0x400000, b'\xff' * 4)
            machine.blob(0x400000 + len(pixels) - 4, bytes((0x44, 0x55, 0x66, 0)))
        kick = int(driver.stdout.readline())
        if kick:
            machine.write('w', 0xe0003000 + doorbell, 0)
        deadline = time.monotonic() + 2
        while machine.read('w', used + 2) != seq:
            if time.monotonic() >= deadline:
                raise TimeoutError(f'GPU command {seq}')
        if seq in (5, 7):
            expected = [tuple(reversed(color)) for color in colors]
            if seq == 7:
                expected[-1] = (0x66, 0x55, 0x44)
            check_frame(stream, path / 'frame.ppm', expected)
        if seq in (12, 14):
            # Replacement must stay visible across retirement of the old front.
            expected = [tuple(reversed(color)) for color in reversed(colors)]
            check_frame(stream, path / 'frame.ppm', expected, 80, 48)
        driver.stdin.write('\n')
        driver.stdin.flush()
    assert driver.wait(timeout=2) == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', default='qemu-system-x86_64')
    parser.add_argument('encoder')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory)
        rom = bytearray(65536)
        rom[-16:-12] = bytes.fromhex('fa f4 eb fd')  # cli; hlt; jmp hlt
        (path / 'halt.bin').write_bytes(rom)
        with subprocess.Popen([args.qemu, '-object',
                               f'memory-backend-file,id=ram,size=64M,mem-path={path}/ram,share=on',
                               '-machine', 'q35,memory-backend=ram', '-m', '64M', '-bios',
                               str(path / 'halt.bin'), '-nodefaults', '-display', 'none',
                               '-device', 'intel-iommu,aw-bits=39',
                               '-device', 'virtio-vga,addr=4,iommu_platform=on', '-qtest', 'stdio', '-qtest-log',
                               '/dev/null', '-qmp', f'unix:{path}/qmp,server=on,wait=off'],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as process:
            try:
                machine = Machine(process)
                machine.command('inl 0xcfc')  # Wait for QEMU initialization.
                with socket.socket(socket.AF_UNIX) as sock:
                    sock.connect(str(path / 'qmp'))
                    with sock.makefile('rwb', buffering=0) as stream:
                        json.loads(stream.readline())
                        qmp(stream, 'qmp_capabilities')
                        with subprocess.Popen([args.encoder, path / 'ram'], stdin=subprocess.PIPE,
                                              stdout=subprocess.PIPE, text=True) as driver:
                            try:
                                exercise(machine, stream, path, driver)
                            finally:
                                if driver.poll() is None:
                                    driver.kill()
            finally:
                process.terminate()
    print('virtio GPU: fenced resource lifetime, full and partial scanout pixels passed')


if __name__ == '__main__':
    main()
