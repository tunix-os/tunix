"""Explicit Q35 preboot fixture; no guest discovery or production PCI policy here."""
import socket
import time


def find_extended(read32, capability):
    offset = 0x100
    seen = set()
    while offset:
        if offset in seen or offset < 0x100 or offset > 0xffc or offset & 3:
            raise RuntimeError('malformed fixture extended capability chain')
        seen.add(offset)
        value = read32(offset)
        if value in (0, 0xffffffff):
            break
        if value & 0xffff == capability:
            return offset
        offset = value >> 20
    raise RuntimeError('fixture capability absent')


def configure(path, enabled):
    """Before vCPUs start, set/read back ACS on the two known fixture root ports.

    Temporarily map the known Q35 ECAM aperture and restore PCIEXBAR/CF8 afterward.
    Firmware then performs normal enumeration; Tunix observes actual ACS controls.
    No firmware roots, catalog groups or guest evidence are injected.
    """
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
        connection.settimeout(3)
        deadline = time.monotonic() + 5
        while True:
            try:
                connection.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() >= deadline:
                    raise RuntimeError('fixture qtest socket unavailable')
                time.sleep(.02)
        with connection.makefile('rwb') as stream:
            def command(value):
                stream.write((value + '\n').encode())
                stream.flush()
                response = stream.readline().decode().split()
                if not response or response[0] != 'OK' or len(response) > 2:
                    raise RuntimeError(f'fixture qtest failed: {response}')
                return int(response[1], 0) if len(response) == 2 else None

            selector = command('inl 0xcf8')
            original = None
            observations = []
            try:
                command('outl 0xcf8 0x80000000')
                if command('inl 0xcfc') != 0x29c08086:
                    raise RuntimeError('fixture requires the Q35 host bridge')
                command('outl 0xcf8 0x80000064')
                high = command('inl 0xcfc')
                command('outl 0xcf8 0x80000060')
                original = command('inl 0xcfc')
                if high or original != 0xb0000000:
                    raise RuntimeError('unexpected preboot fixture PCIEXBAR')
                base = original
                command(f'outl 0xcfc {base | 1}')
                for device in (2, 3):
                    address = base + (device << 15)
                    read = lambda offset: command(f'readl {address + offset}')
                    if (read(0x0c) >> 16) & 0x7f != 1:
                        raise RuntimeError('fixture root port is not a bridge')
                    offset = find_extended(read, 0x0d)
                    supported = command(f'readw {address + offset + 4}')
                    before = command(f'readw {address + offset + 6}')
                    if supported & 0x1f != 0x1f or before:
                        raise RuntimeError('unexpected fixture ACS capability/reset state')
                    desired = 0x1f if enabled else 0
                    command(f'writew {address + offset + 6} {desired}')
                    after = command(f'readw {address + offset + 6}')
                    if after != desired:
                        raise RuntimeError('fixture ACS readback mismatch')
                    observations.append({'device': device, 'offset': offset,
                                         'supported': supported, 'before': before, 'after': after})
            finally:
                if original is not None:
                    command('outl 0xcf8 0x80000060')
                    command(f'outl 0xcfc {original}')
                    if command('inl 0xcfc') != original:
                        raise RuntimeError('fixture PCIEXBAR restoration failed')
                command(f'outl 0xcf8 {selector}')
                if command('inl 0xcf8') != selector:
                    raise RuntimeError('fixture CF8 restoration failed')
            return {'enabled': enabled, 'ports': observations, 'pciexbar_restored': original,
                    'cf8_restored': selector}
