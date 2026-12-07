"""Generate the driver contract shared by the SDK, core and bundled drivers."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import struct
import shutil
import tempfile

from sign_services import write_if_changed

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / 'data/driver-sdk'
INCLUDE = ROOT / 'include/tunix'
COMMON = ['abi.h', 'service.h', 'device.h', 'event.h']
INTERFACES = {
    'launch': [INCLUDE / f for f in COMMON] +
              [ROOT / 'userspace/include/tunix' / f for f in ('capability.h', 'ipc.h')],
    'e1000e': [INCLUDE / 'e1000_queue_layout.hpp'],
    'rtl8169': [INCLUDE / 'hardware/rtl8169.hpp'],
    'virtio-net': [INCLUDE / 'virtio_net_layout.hpp', INCLUDE / 'virtio_ring_layout.hpp'],
    'nic': [INCLUDE / 'nic_queue.h'] +
           [DATA / 'include/tunix/driver/nic_contract.hpp',
            DATA / 'include/tunix/driver/protocol.hpp'],
    'gpu': [INCLUDE / f for f in ('display_console.h', 'display_inventory.h',
            'display_surface.h', 'render.h', 'virtio_gpu_layout.hpp', 'virtio_ring_layout.hpp')],
}
CLASSES = {'edu': ['launch'], 'nic': ['launch', 'nic'], 'gpu': ['launch', 'gpu']}


for provider in ('e1000e', 'virtio-net', 'rtl8169'):
    CLASSES[provider] = ['launch', 'nic', provider]


def fingerprints():
    result = {}
    for name, paths in INTERFACES.items():
        digest = hashlib.sha256()
        for path in paths:
            # The preprocessor handles quotes, comments, line continuations and
            # operators. -fpreprocessed leaves includes and macros unexpanded.
            source = subprocess.check_output(['cpp', '-w', '-P', '-dD', '-fpreprocessed',
                                              '-x', 'c++', '-'], input=path.read_bytes())
            digest.update(path.name.encode() + b'\0' + source + b'\0')
        result[name] = digest.hexdigest()
    return result


def generate(output, release):
    revisions = json.loads((DATA / 'interfaces.json').read_text())
    actual = fingerprints()
    for name, fingerprint in actual.items():
        if revisions[name]['fingerprint'] != fingerprint:
            raise ValueError(f'{name} contract changed: review the ABI and update its revision and fingerprint ({fingerprint})')
    output.mkdir(parents=True, exist_ok=True)
    constants = []
    for name, interfaces in CLASSES.items():
        contract = dict(format=1, target='x86_64-unknown-tunix', api=release,
                        driver_class=('nic' if 'nic' in interfaces else name), interfaces={i: revisions[i] for i in interfaces})
        descriptor = json.dumps(contract, separators=(',', ':'), sort_keys=True).encode()
        write_if_changed(output / (name + '.json'), descriptor + b'\n')
        identifier = name.replace('-', '_')
        constants.append(f'constexpr char {identifier}[] = R"abi({descriptor.decode()})abi";')
        note = struct.pack('<III', 6, len(descriptor), 1) + b'TUNIX\0\0\0' + descriptor
        write_if_changed(output / (name + '.note'), note + bytes(-len(note) % 4))
        # ELF note with a standard header and an owner-specific type. Survives
        # strip and --gc-sections; the kernel can inspect it through PT_NOTE.
        assembly = ('.section .note.tunix.driver,"aR",@note\n.balign 4\n'
                    f'.long 6,{len(descriptor)},1\n.asciz "TUNIX"\n.balign 4\n.byte ' +
                    ','.join(map(str, descriptor)) +
                    '\n.balign 4\n.section .note.GNU-stack,"",@progbits\n')
        write_if_changed(output / (name + '.S'), assembly.encode())
    write_if_changed(output / 'catalog.inc', ('\n'.join(constants) + '\n').encode())


def install(root, contracts):
    dest = root / 'usr/share/tunix/driver-sdk'
    dest.mkdir(parents=True, exist_ok=True)
    for name in CLASSES:
        for extension in ('json', 'S', 'note'):
            filename = f'{name}.{extension}'
            shutil.copyfile(contracts / filename, dest / filename)
    shutil.copyfile(DATA / 'driver.mk', dest / 'driver.mk')
    shutil.copyfile(DATA / 'nic-transport.md', dest / 'nic-transport.md')
    bindir = root / 'usr/bin'
    bindir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(DATA / 'driverctl', bindir / 'driverctl')
    shutil.copytree(DATA / 'include', dest / 'include', dirs_exist_ok=True)


def package(directory, contracts, api):
    import ports
    import tpkg
    from tpkg_image import system_manifest, TARGET
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as temporary:
        root = Path(temporary) / 'root'
        install(root, contracts)
        manifest = system_manifest('tunix-driver-dev', api, json.loads(TARGET.read_text()),
                                   ['tunix-system-api=' + api, 'openssl', 'binutils', 'coreutils', 'grep', 'diffutils', 'tunix-devel'])
        # Package metadata must be independent of the builder's umask.
        for path in root.rglob('*'):
            path.chmod(0o755 if path.is_dir() or path.name == 'driverctl' else 0o644)
        manifest['files'] = ports.inventory(root)
        output = Path(temporary) / f'tunix-driver-dev-{api}.tpkg'
        tpkg.pack(output, manifest, root)
        output.replace(directory / output.name)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--api', required=True)
    parser.add_argument('--packages', type=Path)
    args = parser.parse_args()
    generate(args.output, args.api)
    if args.packages:
        package(args.packages, args.output, args.api)
