# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Pinned FreeBSD VM peer on two private socket-backed Ethernet links."""
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import time
from prepare_freebsd_tcp_peer import NAME, SHA256, IMAGE_SHA256, digest
from smoke import LOCAL_QEMU


class FreeBSDGroup:
    def __init__(self, directory, output):
        self.directory = directory
        self.output = output
        self.closed = False
        image = directory / NAME.removesuffix('.xz')
        self.metadata = json.loads((directory / 'freebsd-tcp-peer.json').read_text())
        if self.metadata['compressed_sha256'] != SHA256 or self.metadata['image_sha256'] != IMAGE_SHA256 or digest(image) != IMAGE_SHA256:
            raise RuntimeError('FreeBSD peer image verification failed; run prepare_freebsd_tcp_peer.py')
        self.work = tempfile.TemporaryDirectory(prefix='tunix-freebsd-peer-')
        work = Path(self.work.name)
        seed = work / 'seed'
        seed.mkdir()
        (seed / 'meta-data').write_text('instance-id: tunix-n5-freebsd-15\nlocal-hostname: tunix-peer\n')
        (seed / 'network-config').write_text('version: 2\nethernets:\n  em0:\n    addresses: [10.0.11.2/24]\n  em1:\n    addresses: [10.0.12.2/24]\n')
        source = Path(__file__).with_name('network_echo_peer.c').read_text()
        commands = [
            'set -eu',
            'uname -a > /dev/console',
            'cc -O2 -Wall -Wextra -Werror /tmp/network-echo-peer.c -o /tmp/network-echo-peer',
            'ifconfig em0 inet 10.0.11.2/24 up -rxcsum -txcsum -tso -lro',
            'ifconfig em1 inet 10.0.12.2/24 up -rxcsum -txcsum -tso -lro',
            'arp -s 10.0.11.1 52:54:00:12:34:56',
            'arp -s 10.0.12.1 52:54:00:12:34:57',
            'ifconfig em0 inet6 fd42:1::2/64 -ifdisabled',
            'ifconfig em1 inet6 fd42:2::2/64 -ifdisabled',
            'ndp -s fd42:1::100 52:54:00:12:34:56',
            'ndp -s fd42:2::100 52:54:00:12:34:57',
            'sleep 2',
            '/tmp/network-echo-peer > /dev/ttyu0 2>&1 &',
        ]
        config = {'network': {'version': 2, 'ethernets': {
                    'em0': {'addresses': ['10.0.11.2/24']},
                    'em1': {'addresses': ['10.0.12.2/24']}}},
                  'write_files': [{'path': '/tmp/network-echo-peer.c', 'content': source}],
                  'runcmd': commands}
        (seed / 'user-data').write_text('#cloud-config\n' + json.dumps(config))
        seed_image = work / 'seed.iso'
        subprocess.run(['xorriso', '-as', 'mkisofs', '-quiet', '-V', 'cidata', '-o',
                        str(seed_image), str(seed)], check=True, capture_output=True)
        pairs = [socket.socketpair() for _ in range(2)]
        self.links = [p[0] for p in pairs]
        self.pending = [bytearray(), bytearray()]
        self.serial = output / 'freebsd-peer.serial'
        self.serial.unlink(missing_ok=True)
        command = [str(LOCAL_QEMU), '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host',
                   '-smp', '2', '-m', '1536M', '-display', 'none', '-monitor', 'none',
                   '-serial', 'file:' + str(self.serial), '-snapshot', '-nic', 'none',
                   '-drive', f'file={image.resolve()},format=qcow2,if=virtio', '-cdrom', str(seed_image)]
        for port in range(2):
            command += ['-netdev', f'socket,id=peer{port},fd={pairs[port][1].fileno()}',
                        '-device', f'e1000e,netdev=peer{port},mac=02:00:00:00:00:02']
        (output / 'freebsd-peer.command.json').write_text(json.dumps(command, indent=2) + '\n')
        self.stderr = (output / 'freebsd-peer.stderr').open('w')
        self.process = subprocess.Popen(command, pass_fds=tuple(p[1].fileno() for p in pairs),
                                        stdout=self.stderr, stderr=self.stderr)
        for _, child in pairs:
            child.close()
        try:
            deadline = time.monotonic() + 240
            while time.monotonic() < deadline:
                for port in range(2):
                    self.pump(port)
                text = self.serial.read_text(errors='replace') if self.serial.exists() else ''
                if all(f'tcp-os-peer: ready link={port}' in text for port in range(2)):
                    return
                if self.process.poll() is not None:
                    raise RuntimeError('FreeBSD peer exited during boot')
                time.sleep(.05)
            raise RuntimeError('FreeBSD peer startup timed out; see freebsd-peer.serial')
        except BaseException:
            self.close()
            raise

    def pump(self, port):
        frames = []
        link = self.links[port]
        data = self.pending[port]
        for _ in range(64):
            if not select.select([link], [], [], 0)[0]:
                break
            block = link.recv(65536)
            if not block:
                raise RuntimeError('FreeBSD peer link closed')
            data.extend(block)
        while len(data) >= 4:
            size = struct.unpack('!I', data[:4])[0]
            if size > 65536:
                raise RuntimeError('FreeBSD peer frame bound')
            if len(data) < size + 4:
                break
            frame = bytes(data[4:4 + size])
            del data[:4 + size]
            if (frame[12:14] == b'\x08\x00' and len(frame) >= 34 and frame[23] == 6) or (frame[12:14] == b'\x86\xdd' and len(frame) >= 54 and frame[20] == 6):
                frames.append(frame.ljust(60, b'\0'))
        return frames

    def close(self):
        if self.closed:
            return
        self.closed = True
        self.process.terminate()
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        for link in self.links:
            link.close()
        self.stderr.close()
        self.work.cleanup()


class FreeBSDPeer:
    def __init__(self, group, port):
        self.group, self.port = group, port

    def handle(self, frame):
        self.group.links[self.port].sendall(struct.pack('!I', len(frame)) + frame)
        return []

    def pump(self):
        return self.group.pump(self.port)

    def verify(self, count):
        text = self.group.serial.read_text(errors='replace')
        if any(text.count(f'tcp-os-peer: complete link={self.port} family={family} ') != count for family in (4, 6)):
            raise RuntimeError('FreeBSD TCP peer did not validate the expected streams')

    def metadata(self):
        return {**self.group.metadata, 'link': self.port}

    def close(self):
        self.group.close()
