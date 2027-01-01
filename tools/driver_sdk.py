# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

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
    'audio': [INCLUDE / name for name in ('audio.h', 'audio_protocol.h', 'audio_device.h')] +
             [DATA / 'include/tunix/driver/audio_queue.hpp', DATA / 'include/tunix/driver/directional_event.hpp'],
    'usb-audio': [INCLUDE / 'usb_audio.h'],
    'hda': [INCLUDE / 'hardware/hda.hpp'],
    'virtio-snd': [INCLUDE / 'virtio_sound_layout.hpp', INCLUDE / 'virtio_ring_layout.hpp'],
    'e1000e': [INCLUDE / 'e1000_queue_layout.hpp'],
    'rtl8169': [INCLUDE / 'hardware/rtl8169.hpp'],
    'virtio-net': [INCLUDE / 'virtio_net_layout.hpp', INCLUDE / 'virtio_ring_layout.hpp'],
    'nic': [INCLUDE / 'nic_queue.h'] +
           [DATA / 'include/tunix/driver/nic_contract.hpp',
            DATA / 'include/tunix/driver/protocol.hpp'],
    'regions': [INCLUDE / 'device_regions.h'],
    'display': [INCLUDE / f for f in ('service_peer.h', 'display_console.h', 'display_inventory.h',
                'display_surface.h', 'display_layout.h', 'display_pool.h', 'display_metadata.h', 'display_desktop.h', 'display_presentation.hpp')] +
               [DATA / 'include/tunix/driver/directional_event.hpp'],
    'render': [INCLUDE / f for f in ('render_allocation.h', 'render_completion.h', 'render.h',
               'event_deadline.h', 'render_image.h', 'render_provider.h', 'render_sync.h',
               'render_memory.h', 'render_queue.h', 'internal/render_queue.hpp',
               'service_io.h', 'display_surface.h', 'service_peer.h')],
    'intel-display': [INCLUDE / 'intel_display.h'],
    'virgl': [INCLUDE / 'virgl.h'],
    'virtio-gpu': [INCLUDE / 'virtio_gpu_layout.hpp', INCLUDE / 'virtio_ring_layout.hpp'],
    # Revision 7 predates separate VirGL negotiation. Hash its original
    # operations, but still check the shared display and allocation ABIs.
    'gpu': [INCLUDE / 'display_console.h', INCLUDE / 'display_inventory.h',
            INCLUDE / 'display_surface.h', DATA / 'legacy/gpu/render.h',
            INCLUDE / 'virtio_gpu_layout.hpp', INCLUDE / 'virtio_ring_layout.hpp'],
}
CLASSES = {'edu': ['launch'], 'nic': ['launch', 'nic'], 'gpu': ['launch', 'gpu']}

CLASSES['display'] = ['launch', 'display', 'regions']
CLASSES['render'] = ['launch', 'render']
CLASSES['usb-audio'] = ['launch', 'audio', 'usb-audio']
CLASSES['hda'] = ['launch', 'audio', 'regions', 'hda']
CLASSES['virtio-snd'] = ['launch', 'audio', 'regions', 'virtio-snd']
CLASSES['intel-gpu'] = [*CLASSES['display'], 'intel-display']
CLASSES['virtio-gpu'] = [*CLASSES['display'], 'render', 'virtio-gpu', 'virgl']

for provider in ('e1000e', 'virtio-net', 'rtl8169'):
    CLASSES[provider] = ['launch', 'nic', provider]


def fingerprints():
    result = {}
    for name, paths in INTERFACES.items():
        digest = hashlib.sha256()
        for path in paths:
            # The preprocessor handles quotes, comments, line continuations and
            # operators. -fpreprocessed leaves includes and macros unexpanded.
            contents = path.read_bytes()
            if name == 'gpu' and path.name == 'render.h':
                # Revision 7 fingerprints the original combined header. Replay
                # its ordering from the live definitions so drift still fails.
                for name_v7 in ('render_allocation.h', 'render_completion.h'):
                    header = INCLUDE / name_v7
                    declaration = header.read_bytes().split(b'#include <stdint.h>\n', 1)[1]
                    contents = contents.replace(f'#include <tunix/{header.name}>'.encode(), declaration.strip())
            source = subprocess.check_output(['cpp', '-w', '-P', '-dD', '-fpreprocessed',
                                              '-x', 'c++', '-'], input=contents)
            digest.update(path.name.encode() + b'\0' + source + b'\0')
        result[name] = digest.hexdigest()
    return result


def driver_class(profile, interfaces):
    # A USB class driver shares the mixer's protocol with PCI drivers.
    # Its launch role and signing scope follow USB ownership instead.
    if 'usb-audio' in interfaces:
        return 'usb-audio'
    if 'audio' in interfaces:
        return 'audio'
    if 'nic' in interfaces:
        return 'nic'
    if 'display' in interfaces or 'render' in interfaces:
        return 'gpu'
    return profile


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
                        driver_class=driver_class(name, interfaces),
                        interfaces={i: revisions[i] for i in interfaces})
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
    constants.append('constexpr struct { const char *name, *bytes; size_t size; } contracts[] = {')
    for name in CLASSES:
        ident = name.replace('-', '_')
        constants.append(f'{{"{name}", {ident}, sizeof({ident}) - 1}},')
    constants.append('};')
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
    # Ship the exact public interface headers used to compute the installed
    # notes. Native builds put this include directory ahead of the system SDK.
    public_headers = {p for files in INTERFACES.values() for p in files if p.is_relative_to(INCLUDE)}
    # Convenience client APIs are versioned by libc independently of the driver wire.
    public_headers.update(INCLUDE / name for name in ('display_selection.h', 'display_frame.h',
                                                    'render_selection.h', 'render_linear.h'))
    for source in sorted(public_headers):
        target = dest / 'include/tunix' / source.relative_to(INCLUDE)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)


def package(directory, contracts, api):
    import ports
    import port_notices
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
        port_notices.install(root, manifest['name'], port_notices.project(manifest['name']))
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
