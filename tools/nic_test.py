#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Isolated raw Ethernet peer; never attaches the guest to a host network."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import json
import re
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
from iommu_test import qmp_commands
import pci_group_fixture
import uefi
from internet_peer import Peer
from ipv6_peer import IPv6Peer
from udp_peer import UdpPeer
from tcp_peer import TcpPeer


def verify_placement(text, owners, cpus):
    """Require scheduler-managed workers; CPU samples do not imply affinity."""
    records = re.findall(r'network-srv: worker=(\d+) cpu=(\d+) socket-owners=(\d+) '
                         r'NICs=(\d+) scheduler-managed', text)
    groups = {1: {}, 2: {}}
    for worker, cpu, count, nics in records:
        worker, cpu, count, nics = map(int, (worker, cpu, count, nics))
        if nics == 0:
            groups.setdefault(0, {})
        if count != owners or nics not in groups or worker >= max(owners, nics) or cpu >= cpus:
            raise RuntimeError('invalid network worker placement evidence')
        if worker in groups[nics]:
            raise RuntimeError('duplicate network worker placement evidence')
        groups[nics][worker] = cpu
    for nics, workers in groups.items():
        if set(workers) != set(range(max(owners, nics))):
            raise RuntimeError('missing network worker placement evidence')
    return {'socket_owners': owners, 'guest_cpus': cpus, 'instances_by_nic_count': groups,
            'kind': 'functional startup CPU samples; affinity is not implied'}


def verify_idle(text, owners):
    """Require completion evidence for every worker in both service incarnations."""
    rows = re.findall(r'network-srv: idle owner=(\d+) waits=(\d+) timed=(\d+)', text)
    counts = {}
    result = []
    for owner, waits, timed in rows:
        owner, waits, timed = map(int, (owner, waits, timed))
        if owner >= max(owners, 2) or not waits or timed > waits:
            raise RuntimeError('invalid network idle evidence')
        counts[owner] = counts.get(owner, 0) + 1
        result.append({'owner': owner, 'waits': waits, 'timed': timed})
    expected = {i: 2 if i < owners else 1 for i in range(max(owners, 2))}
    if counts != expected:
        raise RuntimeError('missing or duplicate network idle evidence')
    return result


def virtio_pair_bytes(rx, tx):
    def align(size, boundary):
        return (size + boundary - 1) & -boundary

    def ring_bytes(depth):
        if not 0 < depth <= 32768 or depth & (depth - 1):
            raise RuntimeError('invalid virtio ring depth')
        return align(18 * depth + 6, 4) + 8 * depth + 6

    data_start = align(align(ring_bytes(rx), 16) + ring_bytes(tx), 4096)
    return align(data_start + (rx + tx) * 2048, 4096)


def verify_nic_groups(text, cpus, expected, depths=None):
    instances = {}
    for backend, size, groups, identity, rx, tx in re.findall(
            r'nic: backend=(e1000e|virtio-net) DMA-bytes=(\d+) queue-pairs=(\d+) instance=(\d+) '
            r'RX-depth=(\d+) TX-depth=(\d+)', text):
        size, groups, identity, rx, tx = map(int, (size, groups, identity, rx, tx))
        if identity in instances or groups != (expected if backend == 'virtio-net' else 1):
            raise RuntimeError('incorrect or duplicate NIC group negotiation')
        if backend == 'virtio-net':
            if size != groups * virtio_pair_bytes(rx, tx):
                raise RuntimeError('virtio DMA backing does not match negotiated queues')
            if depths and (rx, tx) != depths:
                raise RuntimeError('virtio queue sizes do not match the fixture')
        instances[identity] = {'backend': backend, 'groups': groups, 'DMA_bytes': size,
                               'rx_depth': rx, 'tx_depth': tx, 'workers': {}}
    for identity, group, cpu in re.findall(r'nic: instance=(\d+) queue=(\d+) cpu=(\d+) scheduler-managed', text):
        identity, group, cpu = map(int, (identity, group, cpu))
        if identity not in instances or group >= instances[identity]['groups'] or cpu >= cpus or group in instances[identity]['workers']:
            raise RuntimeError('invalid NIC worker placement')
        instances[identity]['workers'][group] = cpu
    if not instances or any(len(row['workers']) != row['groups'] for row in instances.values()):
        raise RuntimeError('incomplete NIC worker placement')
    return instances


def run(args):
    args.output.mkdir(parents=True, exist_ok=True)
    label = ('uefi' if args.uefi else 'bios') + '-' + args.vendor + ('-multi' if args.multi else '') + ('-engines' if args.multi_unit else '')
    if args.interactive:
        label += '-production'
    if args.check_three_bindings:
        label += '-three-bindings'
    if args.dhcp6_bindings != 1:
        label += f'-dhcp6-{args.dhcp6_bindings}'
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    frames = []
    internet = [Peer(0), Peer(1)]
    ipv6 = [IPv6Peer(i, args.dhcp6_bindings) for i in range(2)]
    udp = [UdpPeer(i) for i in range(3 if args.check_three_bindings else 2)]
    if args.tcp_peer == 'linux':
        from tcp_linux_peer import LinuxPeer
        tcp = [LinuxPeer(0), LinuxPeer(1)]
    elif args.tcp_peer == 'freebsd':
        from tcp_freebsd_peer import FreeBSDGroup, FreeBSDPeer
        group = FreeBSDGroup(args.tcp_peer_directory, args.output)
        tcp = [FreeBSDPeer(group, 0), FreeBSDPeer(group, 1)]
    else:
        tcp = [TcpPeer(0), TcpPeer(1)]
    info_sent = False
    with tempfile.TemporaryDirectory(prefix='tunix-nic-') as work:
        # A connected stream uses QEMU's four-byte network-order length framing.
        if args.queues:
            from nic_tap import create
            pairs = [create(port, args.queues if args.nic_model == 'virtio' or port else 1)
                     for port in range(2 if args.multi else 1)]
        else:
            pairs = [socket.socketpair() for _ in range(3 if args.check_three_bindings else 2 if args.multi else 1)]
        hosts = [pair[0] for pair in pairs]
        host, guest = pairs[0]
        qmp, qtest = Path(work) / 'qmp', Path(work) / 'qtest'
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split',
                   '-accel', 'kvm', '-cpu', 'host,migratable=off', '-smp', str(args.cpus), '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null', '-S',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', 'pcie-root-port,id=rp1,bus=pcie.0,addr=2,chassis=1',
                   '-device', 'pcie-pci-bridge,id=bridge1,bus=rp1',
                   '-device', 'edu,id=edu0,bus=bridge1,addr=1',
                   '-device', 'pcie-root-port,id=rp2,bus=pcie.0,addr=3,chassis=2',
                   '-device', 'e1000e,id=nic0,bus=rp2,addr=0,romfile=,mac=52:54:00:12:34:56,netdev=wire',
                   '-netdev', f'socket,id=wire,fd={guest.fileno()}',
                   '-device', ('intel-iommu,id=vi,intremap=on' if args.vendor == 'intel' else
                               'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'),
                   *uefi.flags(args, work)]
        if args.multi_unit:
            command = [part + ',tunix-split-devfn=32' if part.startswith(('intel-iommu,id=vi,', 'amd-iommu,id=vi,')) else part for part in command]
        if args.multi:
            command += ['-device', 'pcie-root-port,id=rp3,bus=pcie.0,addr=4,chassis=3',
                        '-device', 'e1000e,id=nic1,bus=rp3,addr=0,romfile=,mac=52:54:00:12:34:57,netdev=wire1',
                        '-netdev', f'socket,id=wire1,fd={pairs[1][1].fileno()}']
        if args.check_three_bindings:
            command += ['-device', 'pcie-root-port,id=rp4,bus=pcie.0,addr=5,chassis=4',
                        '-device', 'e1000e,id=nic2,bus=rp4,addr=0,romfile=,mac=52:54:00:12:34:58,netdev=wire2',
                        '-netdev', f'socket,id=wire2,fd={pairs[2][1].fileno()}']
        if args.queues:
            for index, part in enumerate(command):
                if part.startswith('socket,id=wire'):
                    port = 1 if part.startswith('socket,id=wire1,') else 0
                    fds = ':'.join(str(fd) for fd in pairs[port][1].fds)
                    command[index] = f'tap,id=wire{port if port else ""},fds={fds},vhost=off'
        if args.nic_model != 'e1000e':
            for index, part in enumerate(command):
                if part.startswith('e1000e,id=') and (args.nic_model == 'virtio' or 'id=nic1,' in part):
                    mq = 'on' if args.queues else 'off'
                    options = (f'virtio-net-pci,disable-legacy=on,iommu_platform=on,ats=off,mq={mq},'
                               f'vectors=2,rx_queue_size={args.virtio_rx_depth},'
                               f'tx_queue_size={args.virtio_tx_depth},')
                    command[index] = part.replace('e1000e,', options, 1)
        if args.normal:
            for device in ('pcie-root-port,id=rp1,bus=pcie.0,addr=2,chassis=1',
                           'pcie-pci-bridge,id=bridge1,bus=rp1',
                           'edu,id=edu0,bus=bridge1,addr=1'):
                index = command.index(device)
                del command[index - 1:index + 1]
            command += ['-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1']
        (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        with (args.output / (label + '.stderr')).open('w') as error:
            process = subprocess.Popen(command, pass_fds=tuple(fd for pair in pairs for fd in (pair[1].fds if args.queues else [pair[1].fileno()])), stderr=error, stdout=error)
            for _, peer in pairs:
                peer.close()
            try:
                ports = (3, 4) if args.multi else (3,) if args.normal else (2, 3)
                if args.check_three_bindings:
                    ports += (5,)
                evidence = pci_group_fixture.configure(qtest, True, ports=ports)
                (args.output / (label + '.acs.json')).write_text(json.dumps(evidence, indent=2) + '\n')
                qmp_commands(qmp, [('cont', {})])
                pending_by_port = [bytearray() for _ in hosts]
                counts = [0 for _ in hosts]
                shared_counts = [0 for _ in hosts]
                starvation_counts = [0 for _ in hosts]
                paired_echo = [None for _ in hosts]
                deadline = time.monotonic() + 120
                while time.monotonic() < deadline:
                    if process.poll() is not None:
                        raise RuntimeError('QEMU exited')
                    for host in select.select(hosts, [], [], .02)[0]:
                        port = hosts.index(host)
                        pending = pending_by_port[port]
                        block = host.recv(65536)
                        if not block:
                            raise RuntimeError('raw peer closed')
                        pending.extend(block)
                        while len(pending) >= 4:
                            size = struct.unpack('!I', pending[:4])[0]
                            if not 60 <= size <= 1514:
                                raise RuntimeError(f'invalid raw frame size {size}')
                            if len(pending) < size + 4:
                                break
                            frame = bytes(pending[4:4 + size]); del pending[:4 + size]
                            # OVMF has a built-in virtio network driver and can
                            # emit firmware discovery frames even with a blank
                            # option ROM. They precede protected Tunix ownership.
                            # Keep strict packet validation after driver startup.
                            if args.uefi and args.nic_model != 'e1000e' and (
                                    not serial.exists() or b'normal runtime ready units=' not in serial.read_bytes()):
                                frames.append({'port': port, 'firmware': True, 'tx': frame.hex()})
                                continue
                            mac = bytes.fromhex('525400123456' if port == 0 else '525400123457')
                            if port == 2:
                                if udp[port].handles(frame):
                                    for response in udp[port].handle(frame):
                                        host.sendall(struct.pack('!I', len(response)) + response)
                                continue
                            if args.multi and frame[12:14] == b'\x86\xdd':
                                selected = tcp[port] if args.tcp_peer != 'scripted' and len(frame) >= 54 and frame[20] == 6 else ipv6[port]
                                for response in selected.handle(frame):
                                    host.sendall(struct.pack('!I', len(response)) + response)
                                continue
                            if args.multi and frame[12:14] in (b'\x08\x00', b'\x08\x06'):
                                is_udp = udp[port].handles(frame)
                                is_tcp = is_udp and frame[12:14] == b'\x08\x00' and frame[23] == 6
                                selected = tcp[port] if is_tcp else udp[port] if is_udp else internet[port]
                                for response in selected.handle(frame):
                                    host.sendall(struct.pack('!I', len(response)) + response)
                                    if is_udp:
                                        frames.append({'port': port, 'udp': True, 'tx': frame.hex(), 'rx': response.hex()})
                                continue
                            if args.multi and frame[12:14] == b'\x88\xb8':
                                group = frame[14]
                                if size != 128 or frame[6:12] != mac or group >= (args.queues or 1) or any(
                                        frame[j] != (j + group) % 256 for j in range(15, size)):
                                    raise RuntimeError('invalid per-group qualification packet')
                                response = frame[6:12] + frame[:6] + frame[12:]
                                host.sendall(struct.pack('!I', size) + response)
                                frames.append({'port': port, 'group': group, 'tx': frame.hex(), 'rx': response.hex()})
                                continue
                            if args.multi and frame[12:14] == b'\x88\xb7':
                                if size != 128 or frame[6:12] != mac or frame[:6] != bytes.fromhex('020000000002') or frame[14:] != bytes([0x55]) * 114:
                                    raise RuntimeError('bad RX starvation packet')
                                host.sendall(struct.pack('!I', size) + frame[6:12] + frame[:6] + frame[12:])
                                starvation_counts[port] += 1
                                frames.append({'port': port, 'starvation': True, 'tx': frame.hex()})
                                continue
                            if args.multi and frame[12:14] == b'\x88\xb6':
                                n = shared_counts[port] % 32
                                if size != 128 or frame[6:12] != mac or frame[:6] != bytes.fromhex('020000000002') or any(frame[j] != (j + n) % 256 for j in range(14, size)):
                                    raise RuntimeError('bad shared queue packet')
                                response = frame[6:12] + frame[:6] + frame[12:]
                                host.sendall(struct.pack('!I', size) + response)
                                shared_counts[port] += 1
                                frames.append({'port': port, 'shared': True, 'tx': frame.hex(), 'rx': response.hex()})
                                continue
                            if frame[6:12] != mac or frame[12:14] != b'\x88\xb5':
                                raise RuntimeError('unexpected raw frame source or EtherType')
                            index = counts[port]
                            round_index = index if index < 20 else index - 20 if index < 32 else index - 32
                            if (index >= 40 or size != [60, 128, 512, 1514][round_index % 4] or
                                    frame[:6] != bytes.fromhex('020000000002') or
                                    frame[14:] != bytes((j + round_index) & 255 for j in range(14, size))):
                                raise RuntimeError('raw frame differs from independent expected payload')
                            response = frame[6:12] + frame[:6] + frame[12:]
                            frames.append({'port': port, 'tx': frame.hex(), 'rx': response.hex()})
                            counts[port] += 1
                            encoded = struct.pack('!I', size) + response
                            if args.multi and index < 20:
                                # Withhold each echo until both independent NICs
                                # have sent this round. Sequential traffic cannot
                                # accidentally satisfy the concurrency gate.
                                if paired_echo[port] is not None:
                                    raise RuntimeError('unexpected unpaired NIC request')
                                paired_echo[port] = encoded
                                if all(item is not None for item in paired_echo):
                                    for peer, item in zip(hosts, paired_echo):
                                        peer.sendall(item)
                                    paired_echo = [None for _ in hosts]
                            else:
                                host.sendall(encoded)
                    if args.tcp_peer != 'scripted':
                        for port, peer in enumerate(tcp):
                            for response in peer.pump():
                                hosts[port].sendall(struct.pack('!I', len(response)) + response)
                                frames.append({'port': port, 'tcp_linux': True, 'rx': response.hex()})
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if args.check_three_bindings and all(marker in text for marker in (
                            'normal runtime ready units=1 DMA=default-deny IRQ=remapped grants=0 bindings=3',
                            'nic-test: third signed driver started and retired',
                            'nic-test: three-scope vector validation and rollback passed',
                            'nic-test: third NIC UDP round trip passed')) and udp[2].datagrams:
                        print(f'PASS {label}: three concurrent signed NIC drivers and third-link UDP')
                        return
                    if 'FAILED' in text or 'PANIC' in text or '[panic]' in text:
                        raise RuntimeError('guest failure; see serial')
                    if args.interactive:
                        if not info_sent and 'tunix$ ' in text:
                            keys = ('i p spc l i n k ret' if args.check_three_bindings
                                    else 'n i c minus i n f o ret')
                            qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key + ' 10'})
                                               for key in keys.split()])
                            info_sent = True
                        observed = (all(f'en5254001234{mac}' in text for mac in (56, 57, 58))
                                    if args.check_three_bindings
                                    else 'ethernet: 52:54:00:12:34:56 max-frame=1514' in text)
                        if observed:
                            expected = 3 if args.check_three_bindings else 1
                            required = (f'init: signed NIC service ready; drivers={expected}',
                                        f'IRQ=remapped grants=0 bindings={expected}',
                                        f'network-srv: {expected} delegated NIC probes passed',
                                        'init: network context ready')
                            if any(marker not in text for marker in required):
                                raise RuntimeError('missing production NIC enrollment, delegation or context')
                            if not args.check_three_bindings and frames:
                                raise RuntimeError('unexpected production traffic')
                            print(f'nic: {label} production init delegated {expected} NIC(s); shell query passed')
                            return
                        continue
                    marker = ('nic-test: two drivers, concurrent traffic, exact-device restart and independent loss passed'
                              if args.multi else 'nic-test: raw TX/RX ring wrap, identity, graceful/forced restart passed')
                    if (marker in text and
                            (not args.normal or ('init: signed NIC service ready' in text and
                                                 'keytest: ready>' in text))):
                        required = ['nic: reviewed fixture handoff with default-deny DMA and IRQ remapping ready',
                                    'service-image: Ed25519/SHA-512 verified NIC drivers; identity only',
                                    'runtime retained profile=hardware',
                                    'iommu: whole-unit handoff epoch=']
                        if args.normal:
                            required = [f'normal runtime ready units={2 if args.multi_unit else 1} DMA=default-deny IRQ=remapped grants=0 bindings={len(hosts)}',
                                        'service-image: Ed25519/SHA-512 verified NIC drivers; identity only',
                                        'runtime retained profile=hardware']
                        if args.multi:
                            if args.owners:
                                placement = verify_placement(text, args.owners, args.cpus)
                                placement['idle'] = verify_idle(text, args.owners)
                                (args.output / (label + '.placement.json')).write_text(
                                    json.dumps(placement, indent=2) + '\n')
                            required += ['service-image: Ed25519/SHA-512 verified network-srv; identity only',
                                         'network-srv: 2 delegated NIC probes passed; starting protocol owners',
                                         'network-srv: 1 delegated NIC probes passed; starting protocol owners',
                                         'nic-test: process-bound delegation, UID forgery and launch rollback passed',
                                         'nic-test: 48 stalled control peers and healthy statistics passed',
                                         'network-srv: foreign NIC queue enrollment refused',
                                         'network-srv: 144 live bundles and stale identity recovery passed',
                                         'network-srv: v1 NIC depth range and wide packet backing passed',
                                         'network TCP: 80 queued loopback connections passed',
                                         'nic-test: IPv4 TCP and UDP loopback passed with no NICs',
                                         'nic-test: 2304 simultaneous UDP endpoints passed',
                                         'nic-test: 288 pending copied RPCs completed and drained',
                                         'nic-test: 288 pending copied RPCs retired on provider loss',
                                         'network direct: 36 tenants and 2112 simultaneous memberships passed',
                                         'network-srv: copied transport growth and reuse passed',
                                         'network-srv: peer loss retained backing without fabricated completion',
                                         'nic-test: stale scope refused and fresh live-process delegation passed',
                                         'nic-test: UDP lifecycle, timeouts, rights, quota and exec passed']
                            if not any(int(peak) >= 4 for peak in re.findall(
                                    r'nic: queue=\d+ [^\r\n]*?drops=0 peak-TX=(\d+)', text)):
                                raise RuntimeError('missing four concurrent TX requests with zero drops')
                        groups = min(args.expected_groups, args.queues or 1)
                        nic_groups = verify_nic_groups(text, args.cpus, groups,
                                                       (args.virtio_rx_depth, args.virtio_tx_depth))
                        if groups > 1:
                            for port in range(len(hosts)):
                                if args.nic_model == 'mixed' and port == 0:
                                    continue
                                observed = {f['group'] for f in frames if f.get('port') == port and 'group' in f}
                                if observed != set(range(groups)):
                                    raise RuntimeError('missing actual RX/TX exchange on a negotiated group')
                        (args.output / (label + '.nic-groups.json')).write_text(json.dumps(nic_groups, indent=2) + '\n')
                        if any(marker not in text for marker in required) or text.count('pci: provider acquired epoch=') != (len(hosts) if args.normal else 2):
                            raise RuntimeError('missing live ownership/remapping evidence')
                        if args.multi and starvation_counts != [12, 8]:
                            raise RuntimeError(f'expected RX starvation traffic, got {starvation_counts}')
                        if args.multi and shared_counts != [96, 64]:
                            raise RuntimeError(f'expected shared traffic on both NICs, got {shared_counts}')
                        if args.multi:
                            ipv6_stats = [{key: getattr(peer, key) for key in
                                           ('dad', 'solicitations', 'reports', 'datagrams', 'dhcp',
                                            'dns', 'mtu_changes', 'requested_bindings')}
                                          for peer in ipv6]
                            (args.output / (label + '.ipv6.json')).write_text(json.dumps(ipv6_stats, indent=2) + '\n')
                            if [peer.datagrams for peer in ipv6] != [6, 3] or any(peer.dhcp < 2 for peer in ipv6):
                                raise RuntimeError(f'missing independent IPv6/DHCPv6 wire traffic: {ipv6_stats}')
                            if not any(b'ra6.x7' in peer.dns_questions for peer in ipv6):
                                raise RuntimeError('missing DNS query beyond the former six-suffix limit')
                            if args.dhcp6_bindings > 1 and any(
                                    peer.requested_bindings != args.dhcp6_bindings or
                                    not set(peer.bindings) <= peer.probed for peer in ipv6):
                                raise RuntimeError(f'missing wide DHCPv6 Request or DAD: {ipv6_stats}')
                            if text.count('network IPv6: live UDP/TCP, scoped envelopes and failed-copy retirement passed') != 2:
                                raise RuntimeError('missing live IPv6 descriptor qualification')
                            for marker in ('network IPv6 DNS: native UDP, TCP fallback and scoped policy passed',
                                           'network IPv6 management: scoped rights, generations, DAD and bound withdrawal passed'):
                                if text.count(marker) != 2:
                                    raise RuntimeError(f'missing IPv6 qualification: {marker}')
                            if text.count('network-dns-coupled: consistent candidate and partial-family result passed') != 2:
                                raise RuntimeError('missing coupled DNS qualification')
                            if text.count('network-dns-scopes: strict failure and libc search/absolute lookup passed') != 2:
                                raise RuntimeError('missing scoped DNS qualification')
                            if text.count('network-dns-live: PASS') != 2:
                                raise RuntimeError('missing live resolver descriptor qualification')
                            if text.count('network DNS policy: sealed replacement, paged observations and ordinal 71 passed') != 2:
                                raise RuntimeError('missing variable-length static DNS qualification')
                            if text.count('network DNS pages: 165 addresses, failed-copy replay and EOF passed') != 2:
                                raise RuntimeError('missing paged resolver qualification')
                            if text.count('network DNS handles: 144 live descriptors on one owner passed') != 2:
                                raise RuntimeError('missing resolver descriptor growth qualification')
                            if text.count('network DNS waiters: 80 simultaneous coalesced lookups passed') != 2:
                                raise RuntimeError('missing resolver waiter growth qualification')
                            if [peer.datagrams for peer in udp] != [6, 3]:
                                raise RuntimeError('missing independent UDP traffic on both NICs')
                            if text.count('nic-test: UDP lifecycle, timeouts, rights, quota and exec passed') != 2:
                                raise RuntimeError('missing UDP lifecycle qualification')
                            for peer, count in zip(tcp, (2, 1)):
                                peer.verify(count)
                            if args.tcp_peer == 'scripted':
                                if any(peer.mtu_changes < count for peer, count in zip(ipv6, (2, 1))):
                                    raise RuntimeError('missing live IPv6 MTU reduction')
                                for peer, count in zip(ipv6, (2, 1)): peer.tcp.verify(count)
                            if text.count('network direct: repeated whole-provider stop/resume passed') != 2:
                                raise RuntimeError('missing complete provider stop/resume qualification')
                            if text.count('network direct: grouped owner lanes, 40 members and independent revocation passed') != 2:
                                raise RuntimeError('missing multiplexed direct group qualification')
                            if text.count('network direct: shared/copy, metadata faults, signals, fork/clone, rights and retirement passed') != 2:
                                raise RuntimeError('missing direct socket qualification')
                            if text.count('network TCP: live stream, transactional accept/read, half-close and refusal passed') != 2:
                                raise RuntimeError('missing TCP socket qualification')
                            for peer, count in zip(internet, (3, 2)):
                                peer.verify(count)
                            if text.count('network-srv: Internet ARP/echo/errors/PMTU/fragments passed') != 5:
                                raise RuntimeError('missing Internet owner qualification markers')
                        if any(count != 40 for count in counts):
                            raise RuntimeError(f'expected 40 frames per port, got {counts}')
                        print(f'nic: {label} raw TX/RX and restart passed ({len(frames)} host-observed frames)')
                        return
                raise RuntimeError('NIC test timeout; see serial')
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill(); process.wait()
                if args.tcp_peer != 'scripted':
                    (args.output / (label + '.tcp-' + args.tcp_peer + '.json')).write_text(json.dumps([peer.metadata() for peer in tcp], indent=2) + '\n')
                    for peer in tcp:
                        peer.close()
                for host in hosts:
                    host.close()
                (args.output / (label + '.internet.json')).write_text(json.dumps([peer.events for peer in internet], indent=2) + '\n')
                (args.output / (label + '.frames.json')).write_text(json.dumps(frames, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', choices=['intel', 'amd'], default='intel')
    parser.add_argument('--disk', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    uefi.arguments(parser)
    parser.add_argument('--normal', action='store_true')
    parser.add_argument('--nic-model', choices=['e1000e', 'virtio', 'mixed'], default='e1000e')
    parser.add_argument('--queues', type=int, help='real multiqueue TAP; requires unshare -Urn')
    parser.add_argument('--multi', action='store_true')
    parser.add_argument('--dhcp6-bindings', type=int, choices=range(1, 41), default=1)
    parser.add_argument('--multi-unit', action='store_true')
    parser.add_argument('--check-three-bindings', action='store_true',
                        help='verify enrollment and concurrent signed driver launch for three NICs')
    parser.add_argument('--cpus', type=int, choices=[2, 4, 8, 16], default=2)
    parser.add_argument('--owners', type=int, choices=tuple(1 << n for n in range(17)))
    parser.add_argument('--expected-groups', type=int, default=1)
    parser.add_argument('--virtio-rx-depth', type=int, default=256)
    parser.add_argument('--virtio-tx-depth', type=int, default=256)
    parser.add_argument('--interactive', action='store_true')
    parser.add_argument('--tcp-peer', choices=['scripted', 'linux', 'freebsd'], default='scripted')
    parser.add_argument('--tcp-peer-directory', type=Path, default=Path('build/network-peers'))
    args = parser.parse_args()
    try:
        virtio_pair_bytes(args.virtio_rx_depth, args.virtio_tx_depth)
    except RuntimeError as error:
        parser.error(str(error))
    if args.queues is not None and not 1 <= args.queues <= 511:
        parser.error('--queues must fit the reviewed virtio notify aperture (1..511)')
    if not 1 <= args.expected_groups <= 511:
        parser.error('--expected-groups must be between 1 and 511')

    if args.interactive and not args.normal:
        parser.error('--interactive requires --normal')
    if args.multi and (not args.normal or (args.interactive and not args.check_three_bindings)):
        parser.error('--multi requires noninteractive --normal')
    if args.check_three_bindings and (not args.multi or args.multi_unit or args.queues or args.nic_model != 'e1000e'):
        parser.error('--check-three-bindings requires --multi with e1000e peers and one remapper')
    if args.multi_unit and not args.multi:
        parser.error('--multi-unit requires --multi')
    if args.owners and not args.multi:
        parser.error('--owners requires --multi')
    if args.tcp_peer != 'scripted' and not args.multi:
        parser.error('--tcp-peer requires --multi')
    if args.queues and (args.nic_model == 'e1000e' or not args.normal or args.tcp_peer != 'scripted'):
        parser.error('--queues requires normal virtio/mixed scripted-peer profile')
    run(args)
