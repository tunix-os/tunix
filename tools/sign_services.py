#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Sign embedded service identities; only public artifacts enter the kernel."""
import argparse
import fcntl
import hashlib
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile

DOMAIN = b'TUNIX-SERVICE\0\0\0'
SPKI_PREFIX = bytes.fromhex('302a300506032b6570032100')


def openssl(*args):
    result = subprocess.run(['openssl', *map(str, args)], capture_output=True)
    if result.returncode:
        # Never include key data or tool output in a build log.
        raise ValueError('OpenSSL operation failed: ' + str(args[0]))
    return result.stdout


def private_file(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError('signing key must be an owner-only regular file')


def write_if_changed(path, data, mode=0o644):
    if path.exists() and path.read_bytes() == data:
        return
    fd, temporary = tempfile.mkstemp(prefix=path.name + '.', dir=path.parent)
    try:
        with os.fdopen(fd, 'wb') as stream:
            os.fchmod(stream.fileno(), mode)
            stream.write(data)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def key_material(output):
    keys = output / 'keys'
    if not keys.exists():
        temporary = Path(tempfile.mkdtemp(prefix='keys.', dir=output))
        try:
            private = openssl('genpkey', '-algorithm', 'ED25519')
            write_if_changed(temporary / 'private.pem', private, 0o600)
            write_if_changed(temporary / 'build-id', os.urandom(32), 0o600)
            temporary.rename(keys)  # Publish a complete key/identity pair under the build lock.
        finally:
            if temporary.exists():
                shutil.rmtree(temporary)
    info = keys.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError('signing keys must reside in an owner-only directory')
    private_file(keys / 'private.pem')
    private_file(keys / 'build-id')
    public = openssl('pkey', '-in', keys / 'private.pem', '-pubout', '-outform', 'DER')
    build_id = (keys / 'build-id').read_bytes()
    if len(public) != 44 or public[:12] != SPKI_PREFIX or len(build_id) != 32:
        raise ValueError('invalid Ed25519 key or build identity; refusing implicit rotation')
    return keys / 'private.pem', public[12:] + build_id


def record(image, role, trust, private, work):
    digest = hashlib.sha512()
    with image.open('rb') as stream:
        magic = stream.read(4)
        if magic != b'\x7fELF':
            raise ValueError('service image must be an ELF file')
        digest.update(magic)
        length = len(magic)
        while chunk := stream.read(1024 * 1024):
            digest.update(chunk)
            length += len(chunk)
    payload = (DOMAIN + struct.pack('<IIIIIIQ', 1, 160, 1, role, 1, 1, length) +
               trust[32:] + digest.digest() + bytes(16))
    assert len(payload) == 160
    message = work / 'payload'
    message.write_bytes(payload)
    signature = openssl('pkeyutl', '-sign', '-rawin', '-inkey', private, '-in', message)
    if len(signature) != 64:
        raise ValueError('unexpected Ed25519 signature length')
    return payload + signature


def sign(output, init, edu, nic=None, terminal=None, input_service=None, compatibility=None, stream=None, network=None, user_service=None, storage_service=None, gpu=None, virtio_net=None, rtl8169=None, display_policy=None, intel_gpu=None, device_policy=None):
    output.mkdir(parents=True, exist_ok=True)
    with (output / 'lock').open('a+b') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        private, trust = key_material(output)
        with tempfile.TemporaryDirectory(prefix='sign.', dir=output) as work:
            signed = [(name, record(image, role, trust, private, Path(work)))
                      for name, image, role in [('init.record', init, 1), ('edu.record', edu, 2)] +
                      ([('nic.record', nic, 3)] if nic else []) +
                      ([('terminal.record', terminal, 4)] if terminal else []) +
                      ([('input.record', input_service, 5)] if input_service else []) +
                      ([('compat.record', compatibility, 6)] if compatibility else []) +
                      ([('stream.record', stream, 7)] if stream else []) +
                      ([('network.record', network, 8)] if network else []) +
                      ([('user.record', user_service, 9)] if user_service else []) +
                      ([('storage.record', storage_service, 10)] if storage_service else []) +
                      ([('virtio-net.record', virtio_net, 3)] if virtio_net else []) +
                      ([('rtl8169.record', rtl8169, 3)] if rtl8169 else []) +
                      ([('gpu.record', gpu, 11)] if gpu else []) +
                      ([('intel-gpu.record', intel_gpu, 11)] if intel_gpu else []) +
                      ([('display-policy.record', display_policy, 12)] if display_policy else []) +
                      ([('device-policy.record', device_policy, 13)] if device_policy else [])]
        # Interrupted multi-file publication cannot authorize an image: the next
        # build repairs the public outputs and the kernel checks the entire set.
        write_if_changed(output / 'trust.bin', trust)
        for name, data in signed:
            write_if_changed(output / name, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--init', type=Path, required=True)
    parser.add_argument('--edu', type=Path, required=True)
    parser.add_argument('--nic', type=Path)
    parser.add_argument('--terminal', type=Path)
    parser.add_argument('--input', type=Path)
    parser.add_argument('--compatibility', type=Path)
    parser.add_argument('--stream', type=Path)
    parser.add_argument('--network', type=Path)
    parser.add_argument('--user', type=Path)
    parser.add_argument('--storage', type=Path)
    parser.add_argument('--virtio-net', type=Path)
    parser.add_argument('--rtl8169', type=Path)
    parser.add_argument('--gpu', type=Path)
    parser.add_argument('--display-policy', type=Path)
    parser.add_argument('--intel-gpu', type=Path)
    parser.add_argument('--device-policy', type=Path)
    args = parser.parse_args()
    try:
        sign(args.output, args.init, args.edu, args.nic, args.terminal, args.input, args.compatibility, args.stream, args.network, args.user, args.storage, args.gpu, args.virtio_net, args.rtl8169, args.display_policy, args.intel_gpu, args.device_policy)
    except (OSError, ValueError) as error:
        parser.exit(1, f'service signing: {error}\n')


if __name__ == '__main__':
    main()
